// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx_predictor_internal.hpp"
#include "takx/rx.hpp"
#include <type_traits>

namespace takx::detail {

    namespace {
        // =====================================================================
        // Slice-by-8 IEEE CRC-32 Tables (~6x faster than byte-at-a-time CRC-32)
        // =====================================================================
        constexpr std::array<std::array<uint32_t, 256>, 8> kCrc32Slice = []() constexpr {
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
    } // namespace

    uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len) noexcept {
        size_t i = 0;
        for (; i + 8u <= len; i += 8u) {
            uint64_t const w = rans::read_u64_le(data + i) ^ static_cast<uint64_t>(crc);
            crc = kCrc32Slice[7][(w >> 0) & 0xFFu] ^ kCrc32Slice[6][(w >> 8) & 0xFFu] ^
                  kCrc32Slice[5][(w >> 16) & 0xFFu] ^ kCrc32Slice[4][(w >> 24) & 0xFFu] ^
                  kCrc32Slice[3][(w >> 32) & 0xFFu] ^ kCrc32Slice[2][(w >> 40) & 0xFFu] ^
                  kCrc32Slice[1][(w >> 48) & 0xFFu] ^ kCrc32Slice[0][(w >> 56) & 0xFFu];
        }
        for (; i < len; ++i) {
            crc = kCrc32Slice[0][(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
        }
        return crc;
    }

    uint32_t crc32_ieee(const uint8_t *data, size_t len) noexcept {
        return crc32_update(0xFFFFFFFFu, data, len) ^ 0xFFFFFFFFu;
    }

    uint32_t crc32_chunk(uint8_t type, uint64_t payload_len, const uint8_t *payload) noexcept {
        std::array<uint8_t, 9> hdr{};
        hdr[0] = type;
        for (int i = 0; i < 8; ++i)
            hdr[size_t{1} + static_cast<size_t>(i)] = static_cast<uint8_t>((payload_len >> (8 * i)) & 0xFFu);
        uint32_t crc = crc32_update(0xFFFFFFFFu, hdr.data(), hdr.size());
        crc = crc32_update(crc, payload, static_cast<size_t>(payload_len));
        return crc ^ 0xFFFFFFFFu;
    }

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
                max_bw = std::max(max_bw, req_signed_bits(q[static_cast<size_t>(g) + static_cast<size_t>(j)]));
            }
            if (max_bw == 0) {
                bw.write_bits(0u, hdr_bits);
            } else {
                int const w = std::clamp(max_bw, 2, max_w);
                bw.write_bits(static_cast<uint64_t>(w - 1), hdr_bits);
                uint32_t const mask = (1u << w) - 1u;
                for (int j = 0; j < cnt; ++j) {
                    uint32_t const uv =
                        static_cast<uint32_t>(q[static_cast<size_t>(g) + static_cast<size_t>(j)]) & mask;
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
        ByteReader r(data);
        r.seek(off, "TAK-X truncated LPC order");
        int const P = static_cast<int>(r.read_u8("TAK-X truncated LPC order"));
        if (P > kMaxLpcOrder) throw std::runtime_error("TAK-X invalid LPC order");
        q_out.assign(static_cast<size_t>(P), 0);
        if (P == 0) return r.pos();

        size_t nbytes = r.read_u8("TAK-X truncated PARCOR byte length");
        if ((nbytes & 0x80u) != 0u) {
            nbytes = (nbytes & 0x7Fu) | (static_cast<size_t>(r.read_u8("TAK-X truncated PARCOR byte length hi")) << 7);
        }
        if (nbytes > 1024u) throw std::runtime_error("TAK-X truncated PARCOR payload");
        auto packed = r.read_span(nbytes, "TAK-X truncated PARCOR payload");

        rans::FastBitReader br(packed);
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
                q_out[static_cast<size_t>(g) + static_cast<size_t>(j)] = val;
            }
        }
        return r.pos();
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
            for (int j = 0; j < cnt; ++j)
                max_bw = std::max(max_bw, req_signed_bits(q[static_cast<size_t>(g) + static_cast<size_t>(j)]));
            payload_bits += hdr_bits + ((max_bw == 0) ? 0 : cnt * std::clamp(max_bw, 2, max_w));
        }
        int const nbytes = (payload_bits + 7) / 8;
        return (1 + (nbytes >= 128 ? 2 : 1) + nbytes) * 8;
    }

    void pack_direct_lpc_q15(const std::vector<int32_t> &c_lag, std::vector<uint8_t> &out) {
        int P = static_cast<int>(c_lag.size());
        while (P > 0 && c_lag[static_cast<size_t>(P - 1)] == 0) --P;
        out.push_back(static_cast<uint8_t>(P));
        if (P == 0) return;
        rans::FastBitWriter bw;
        bw.reserve_bytes(static_cast<size_t>(P) * size_t{2});
        for (int g = 0; g < P; g += 4) {
            int const cnt = std::min(4, P - g);
            int max_bw = 0;
            for (int j = 0; j < cnt; ++j) {
                max_bw = std::max(max_bw, req_signed_bits(c_lag[static_cast<size_t>(g) + static_cast<size_t>(j)]));
            }
            if (max_bw == 0) {
                bw.write_bits(0u, 5);
            } else {
                int const w = std::clamp(max_bw, 2, 20);
                bw.write_bits(static_cast<uint64_t>(w - 1), 5);
                uint32_t const mask = (1u << w) - 1u;
                for (int j = 0; j < cnt; ++j) {
                    bw.write_bits(static_cast<uint32_t>(c_lag[static_cast<size_t>(g) + static_cast<size_t>(j)]) & mask,
                                  w);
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

    size_t unpack_direct_lpc_q15(std::span<const uint8_t> data, size_t off, std::vector<int32_t> &c_lag_out) {
        ByteReader r(data);
        r.seek(off, "TAK-X truncated direct LPC order");
        int const P = static_cast<int>(r.read_u8("TAK-X truncated direct LPC order"));
        if (P > kMaxLpcOrder) throw std::runtime_error("TAK-X invalid direct LPC order");
        c_lag_out.assign(static_cast<size_t>(P), 0);
        if (P == 0) return r.pos();
        size_t nbytes = r.read_u8("TAK-X truncated direct LPC length");
        if ((nbytes & 0x80u) != 0u) {
            nbytes = (nbytes & 0x7Fu) | (static_cast<size_t>(r.read_u8("TAK-X truncated direct LPC length hi")) << 7);
        }
        if (nbytes > 1024u) throw std::runtime_error("TAK-X truncated direct LPC payload");
        auto packed = r.read_span(nbytes, "TAK-X truncated direct LPC payload");
        rans::FastBitReader br(packed);
        for (int g = 0; g < P; g += 4) {
            int const cnt = std::min(4, P - g);
            uint32_t const code = static_cast<uint32_t>(br.read_bits(5));
            if (code == 0u) continue;
            if (code > 19u) throw std::runtime_error("TAK-X invalid direct LPC group width");
            int const w = static_cast<int>(code + 1u);
            uint32_t const sign_bit = 1u << (w - 1);
            for (int j = 0; j < cnt; ++j) {
                uint32_t const raw = static_cast<uint32_t>(br.read_bits(w));
                int32_t const val = static_cast<int32_t>((raw ^ sign_bit) - sign_bit);
                if (val < -524287 || val > 524287) throw std::runtime_error("TAK-X direct LPC tap out of range");
                c_lag_out[static_cast<size_t>(g) + static_cast<size_t>(j)] = val;
            }
        }
        return r.pos();
    }

    int estimate_direct_lpc_pack_bits(const std::vector<int32_t> &c_lag) noexcept {
        int P = static_cast<int>(c_lag.size());
        while (P > 0 && c_lag[static_cast<size_t>(P - 1)] == 0) --P;
        if (P == 0) return 8;
        int payload_bits = 0;
        for (int g = 0; g < P; g += 4) {
            int const cnt = std::min(4, P - g);
            int max_bw = 0;
            for (int j = 0; j < cnt; ++j)
                max_bw = std::max(max_bw, req_signed_bits(c_lag[static_cast<size_t>(g) + static_cast<size_t>(j)]));
            payload_bits += 5 + ((max_bw == 0) ? 0 : cnt * std::clamp(max_bw, 2, 20));
        }
        int const nbytes = (payload_bits + 7) / 8;
        return (1 + (nbytes >= 128 ? 2 : 1) + nbytes) * 8;
    }

    void expand_direct_lpc_q15(const std::vector<int32_t> &c_lag, ExpandedLpc &out) {
        int P = static_cast<int>(c_lag.size());
        while (P > 0 && c_lag[static_cast<size_t>(P - 1)] == 0) --P;
        out.order = P;
        out.qbits = 15;
        out.fits_i16 = true;
        out.sum_abs = 0;
        out.max_abs = 0;
        out.prog_len = 0;
        out.prog_rev_base = nullptr;
        out.prog_rev_base_end = 0;
        if (P == 0) return;
        int64_t sum_abs = 0, max_abs = 0;
        for (int j = 0; j < P; ++j) {
            int32_t const c32 = c_lag[static_cast<size_t>(j)];
            out.c_rev32[static_cast<size_t>(P - 1 - j)] = c32;
            int64_t const ab = std::abs(static_cast<int64_t>(c32));
            sum_abs += ab;
            max_abs = std::max(max_abs, ab);
        }
        out.sum_abs = sum_abs;
        out.max_abs = max_abs;
        build_lpc_i16_split(out, true);
    }

    namespace {
#if TAK_X86_SIMD
        template <bool NeedProg = false>
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        int levinson_expand_avx2(const int32_t *q, uint8_t grid_mode, int m_start, int m_end, int64_t *a,
                                 int64_t &max_bound, LevinsonState *save_state, int save_stage,
                                 std::array<int32_t, kMaxLpcOrder> *prog_out = nullptr, int q_shift = 5,
                                 int64_t q_round = 16) noexcept {
            constexpr int64_t kI32MaxA = 2147483647LL;
            __m256i const vbias = _mm256_set1_epi64x((1LL << 62) + 16384LL);
            __m256i const vsub = _mm256_set1_epi64x(1LL << 47);
            __m256i const vqr = NeedProg ? _mm256_set1_epi64x(q_round) : _mm256_setzero_si256();
            __m256i const vsign64 =
                NeedProg ? _mm256_set1_epi64x(std::numeric_limits<int64_t>::min()) : _mm256_setzero_si256();
            __m256i const vsign_sh64 = NeedProg ? _mm256_set1_epi64x(1LL << (63 - q_shift)) : _mm256_setzero_si256();
            __m128i const v_qsh = NeedProg ? _mm_cvtsi32_si128(q_shift) : _mm_setzero_si128();
            __m256i const vzero = _mm256_setzero_si256();
            __m128i const vlim_lo = NeedProg ? _mm_set1_epi32(-16777215) : _mm_setzero_si128();
            __m128i const vlim_hi = NeedProg ? _mm_set1_epi32(16777215) : _mm_setzero_si128();
            int m = m_start;
            for (; m < m_end; ++m) {
                int64_t const Km = static_cast<int64_t>(dequant_parcor_q15(m, q[m], grid_mode));
                if (Km != 0) {
                    int64_t const abs_km = (Km < 0) ? -Km : Km;
                    if (abs_km > 32768LL) return m;
                    if (max_bound > kI32MaxA) {
                        int64_t exact_max = 0;
                        for (int j = 0; j < m; ++j) exact_max = std::max(exact_max, std::abs(a[j]));
                        max_bound = exact_max;
                        if (max_bound > kI32MaxA) return m;
                    }
                    int const half_m = m / 2;
                    __m256i const vkm = _mm256_set1_epi64x(Km);
                    int j = 0;
                    for (; j + 3 < half_m; j += 4) {
                        __m256i const vaj = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(a + j));
                        __m256i const vam_raw = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(a + (m - 4 - j)));
                        __m256i const vam = _mm256_permute4x64_epi64(vam_raw, 0x1B);
                        __m256i const pm = _mm256_sub_epi64(
                            _mm256_srli_epi64(_mm256_add_epi64(_mm256_mul_epi32(vkm, vam), vbias), 15), vsub);
                        __m256i const pj = _mm256_sub_epi64(
                            _mm256_srli_epi64(_mm256_add_epi64(_mm256_mul_epi32(vkm, vaj), vbias), 15), vsub);
                        __m256i const nj = _mm256_add_epi64(vaj, pm);
                        __m256i const nm = _mm256_add_epi64(vam, pj);
                        _mm256_storeu_si256(reinterpret_cast<__m256i *>(a + j), nj);
                        _mm256_storeu_si256(reinterpret_cast<__m256i *>(a + (m - 4 - j)),
                                            _mm256_permute4x64_epi64(nm, 0x1B));
                    }
                    for (; j < half_m; ++j) {
                        int64_t const aj = a[j];
                        int64_t const am = a[m - 1 - j];
                        a[j] = aj + ((Km * am + 16384LL) >> 15);
                        a[m - 1 - j] = am + ((Km * aj + 16384LL) >> 15);
                    }
                    if ((m & 1) != 0) {
                        int64_t const amid = a[half_m];
                        a[half_m] = amid + ((Km * amid + 16384LL) >> 15);
                    }
                    max_bound = max_bound + ((abs_km * max_bound) >> 15) + 1LL;
                    max_bound = std::max(max_bound, abs_km << 5);
                }
                a[m] = Km << 5;
                if (save_state != nullptr && m + 1 == save_stage) {
                    std::memcpy(save_state->a.data(), a, static_cast<size_t>(save_stage) * sizeof(int64_t));
                    save_state->max_bound = max_bound;
                    save_state->stage = save_stage;
                }
                if constexpr (NeedProg) {
                    int const ord = m + 1;
                    if (ord < m_end) {
                        int32_t *__restrict dst = prog_out[ord].data();
                        int j = 0;
                        for (; j + 3 < ord; j += 4) {
                            __m256i const vsum =
                                _mm256_add_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(a + j)), vqr);
                            __m256i const vsh =
                                _mm256_sub_epi64(_mm256_srl_epi64(_mm256_xor_si256(vsum, vsign64), v_qsh), vsign_sh64);
                            __m256i const vneg = _mm256_sub_epi64(vzero, vsh);
                            __m128i const lo = _mm256_castsi256_si128(vneg);
                            __m128i const hi = _mm256_extracti128_si256(vneg, 1);
                            __m128i p32 =
                                _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(lo), _mm_castsi128_ps(hi), 0x88));
                            p32 = _mm_min_epi32(_mm_max_epi32(p32, vlim_lo), vlim_hi);
                            _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + ord - 4 - j),
                                             _mm_shuffle_epi32(p32, 0x1B));
                        }
                        for (; j < ord; ++j) {
                            int64_t const tap = -((a[j] + q_round) >> q_shift);
                            dst[ord - 1 - j] = static_cast<int32_t>(std::clamp<int64_t>(tap, -16777215LL, 16777215LL));
                        }
                    }
                }
            }
            if constexpr (!NeedProg) {
                (void)prog_out;
                (void)q_shift;
                (void)q_round;
                (void)vqr;
                (void)vsign64;
                (void)vsign_sh64;
                (void)v_qsh;
                (void)vzero;
                (void)vlim_lo;
                (void)vlim_hi;
            }
            return m;
        }

#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        int64_t lpc_dot_i32_avx2(const int32_t *__restrict pr, const int32_t *__restrict x32, int n) noexcept {
            __m256i acc0 = _mm256_setzero_si256();
            __m256i acc1 = _mm256_setzero_si256();
            int j = 0;
            for (; j + 7 < n; j += 8) {
                __m256i const vp = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(pr + j));
                __m256i const vx = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(x32 + j));
                acc0 = _mm256_add_epi64(acc0, _mm256_mul_epi32(vp, vx));
                acc1 = _mm256_add_epi64(acc1, _mm256_mul_epi32(_mm256_srli_epi64(vp, 32), _mm256_srli_epi64(vx, 32)));
            }
            __m256i const sum4 = _mm256_add_epi64(acc0, acc1);
            __m128i const sum2 = _mm_add_epi64(_mm256_castsi256_si128(sum4), _mm256_extracti128_si256(sum4, 1));
            __m128i const sum1 = _mm_add_epi64(sum2, _mm_srli_si128(sum2, 8));
            int64_t sum = extract_lo_i64_avx2(sum1);
            for (; j < n; ++j) sum += static_cast<int64_t>(pr[j]) * static_cast<int64_t>(x32[j]);
            return sum;
        }

#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void lpc_dot_i32_pair_avx2(const int32_t *__restrict pa, const int32_t *__restrict pb,
                                   const int32_t *__restrict x32, int n, int64_t &sa_out, int64_t &sb_out) noexcept {
            __m256i aa0 = _mm256_setzero_si256(), aa1 = _mm256_setzero_si256();
            __m256i ab0 = _mm256_setzero_si256(), ab1 = _mm256_setzero_si256();
            int j = 0;
            for (; j + 7 < n; j += 8) {
                __m256i const vx = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(x32 + j));
                __m256i const vx_hi = _mm256_srli_epi64(vx, 32);
                __m256i const vpa = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(pa + j));
                __m256i const vpb = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(pb + j));
                aa0 = _mm256_add_epi64(aa0, _mm256_mul_epi32(vpa, vx));
                aa1 = _mm256_add_epi64(aa1, _mm256_mul_epi32(_mm256_srli_epi64(vpa, 32), vx_hi));
                ab0 = _mm256_add_epi64(ab0, _mm256_mul_epi32(vpb, vx));
                ab1 = _mm256_add_epi64(ab1, _mm256_mul_epi32(_mm256_srli_epi64(vpb, 32), vx_hi));
            }
            __m256i const sa4 = _mm256_add_epi64(aa0, aa1);
            __m128i const sa2 = _mm_add_epi64(_mm256_castsi256_si128(sa4), _mm256_extracti128_si256(sa4, 1));
            int64_t sa = extract_lo_i64_avx2(_mm_add_epi64(sa2, _mm_srli_si128(sa2, 8)));
            __m256i const sb4 = _mm256_add_epi64(ab0, ab1);
            __m128i const sb2 = _mm_add_epi64(_mm256_castsi256_si128(sb4), _mm256_extracti128_si256(sb4, 1));
            int64_t sb = extract_lo_i64_avx2(_mm_add_epi64(sb2, _mm_srli_si128(sb2, 8)));
            for (; j < n; ++j) {
                int64_t const xj = static_cast<int64_t>(x32[j]);
                sa += static_cast<int64_t>(pa[j]) * xj;
                sb += static_cast<int64_t>(pb[j]) * xj;
            }
            sa_out = sa;
            sb_out = sb;
        }

#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        double fft_max_abs_d_avx2(const double *__restrict x, int n) noexcept {
            __m256d const vabs_mask = _mm256_castsi256_pd(_mm256_set1_epi64x(0x7FFFFFFFFFFFFFFFLL));
            __m256d vmax0 = _mm256_setzero_pd();
            __m256d vmax1 = _mm256_setzero_pd();
            int i = 0;
            for (; i + 7 < n; i += 8) {
                vmax0 = _mm256_max_pd(vmax0, _mm256_and_pd(_mm256_loadu_pd(x + i), vabs_mask));
                vmax1 = _mm256_max_pd(vmax1, _mm256_and_pd(_mm256_loadu_pd(x + i + 4), vabs_mask));
            }
            __m256d const vmax = _mm256_max_pd(vmax0, vmax1);
            __m128d const m2 = _mm_max_pd(_mm256_castpd256_pd128(vmax), _mm256_extractf128_pd(vmax, 1));
            __m128d const m1 = _mm_max_sd(m2, _mm_unpackhi_pd(m2, m2));
            double res = _mm_cvtsd_f64(m1);
            for (; i < n; ++i) {
                double const ax = std::abs(x[i]);
                if (ax > res) res = ax;
            }
            return res;
        }
#endif

        bool
        try_expand_parcor_levinson_impl(const std::vector<int32_t> &q, uint8_t grid_mode, bool need_progressive,
                                        ExpandedLpc &out, int qbits, const LevinsonState *resume_state,
                                        LevinsonState *save_state, int save_stage,
                                        const std::vector<std::array<int32_t, kMaxLpcOrder>> *resume_prog = nullptr) {
            int P = static_cast<int>(q.size());
            while (P > 0 && q[static_cast<size_t>(P - 1)] == 0) --P;
            out.order = P;
            out.qbits = qbits;
            out.fits_i16 = true;
            out.n_ovf = 0;
            out.n_chunks = 0;
            out.sum_abs = 0;
            out.max_abs = 0;
            out.prog_len = 0;
            out.prog_rev_base = nullptr;
            out.prog_rev_base_end = 0;
            if (save_state != nullptr) save_state->stage = 0;
            if (P == 0) return true;

            int const q_shift = 20 - qbits;               // 7 for Q13, 5 for Q15
            int64_t const q_round = 1LL << (q_shift - 1); // 64 for Q13, 16 for Q15

            if (need_progressive && P > 1) {
                if (out.prog_rev.size() < static_cast<size_t>(P)) out.prog_rev.resize(static_cast<size_t>(P));
                out.prog_len = P;
            }

            auto step_update = [](int64_t base, int64_t km, int64_t other, int64_t &dst) noexcept -> bool {
                Int128 term = Int128::mul(km, other);
                term += Int128(16384LL);
                Int128 const next = Int128(base) + term.shr(15);
                if (next.exceeds_abs_limit(kLevinsonSafetyLimit)) return false;
                dst = next.to_i64();
                return true;
            };

            alignas(32) int64_t a[kMaxLpcOrder]; // Q20 (written before read)
            constexpr int64_t kFastMaxA = (1LL << 45);
            int64_t max_bound = 0;
            int m_start = 0;
            bool const can_resume =
                (resume_state != nullptr && resume_state->stage > 0 && resume_state->stage <= P) &&
                (!need_progressive || (resume_prog != nullptr &&
                                       static_cast<int>(resume_prog->size()) > std::min(resume_state->stage, P - 1)));
            if (can_resume) {
                m_start = resume_state->stage;
                std::memcpy(a, resume_state->a.data(), static_cast<size_t>(m_start) * sizeof(int64_t));
                max_bound = resume_state->max_bound;
                if (need_progressive) {
                    out.prog_rev_base = resume_prog->data();
                    out.prog_rev_base_end = std::min(m_start, P - 1);
                }
            }
#if TAK_X86_SIMD
            if (P >= 8 && takx::simd::cpu_supports_avx2()) {
                if (need_progressive) {
                    m_start = levinson_expand_avx2<true>(q.data(), grid_mode, m_start, P, a, max_bound, save_state,
                                                         save_stage, out.prog_rev.data(), q_shift, q_round);
                } else {
                    m_start = levinson_expand_avx2<false>(q.data(), grid_mode, m_start, P, a, max_bound, save_state,
                                                          save_stage, nullptr, q_shift, q_round);
                }
            }
#endif
            for (int m = m_start; m < P; ++m) {
                int64_t const Km = static_cast<int64_t>(dequant_parcor_q15(m, q[static_cast<size_t>(m)], grid_mode));
                if (Km != 0) {
                    int64_t const abs_km = (Km < 0) ? -Km : Km;
                    int const half_m = m / 2;
                    if (max_bound > kFastMaxA) {
                        int64_t exact_max = 0;
                        for (int j = 0; j < m; ++j)
                            exact_max = std::max(exact_max, std::abs(a[static_cast<size_t>(j)]));
                        max_bound = exact_max;
                    }
                    if (max_bound <= kFastMaxA && abs_km <= 32768LL) {
                        // |Km * other| <= 2^15 * 2^45 = 2^60; |next| <= 2^46 + 1 < kLevinsonSafetyLimit (2^48).
                        for (int j = 0; j < half_m; ++j) {
                            int64_t const aj = a[static_cast<size_t>(j)];
                            int64_t const am = a[static_cast<size_t>(m - 1 - j)];
                            a[static_cast<size_t>(j)] = aj + ((Km * am + 16384LL) >> 15);
                            a[static_cast<size_t>(m - 1 - j)] = am + ((Km * aj + 16384LL) >> 15);
                        }
                        if ((m & 1) != 0) {
                            int64_t const amid = a[static_cast<size_t>(half_m)];
                            a[static_cast<size_t>(half_m)] = amid + ((Km * amid + 16384LL) >> 15);
                        }
                        max_bound = max_bound + ((abs_km * max_bound) >> 15) + 1LL;
                    } else {
                        for (int j = 0; j < half_m; ++j) {
                            int64_t const aj = a[static_cast<size_t>(j)];
                            int64_t const am = a[static_cast<size_t>(m - 1 - j)];
                            int64_t nj = 0;
                            int64_t nm = 0;
                            if (!step_update(aj, Km, am, nj) || !step_update(am, Km, aj, nm)) {
                                out.order = 0;
                                out.prog_len = 0;
                                out.prog_rev_base = nullptr;
                                out.prog_rev_base_end = 0;
                                if (save_state != nullptr) save_state->stage = 0;
                                return false;
                            }
                            a[static_cast<size_t>(j)] = nj;
                            a[static_cast<size_t>(m - 1 - j)] = nm;
                        }
                        if ((m & 1) != 0) {
                            int const mid = m / 2;
                            int64_t const amid = a[static_cast<size_t>(mid)];
                            int64_t nmid = 0;
                            if (!step_update(amid, Km, amid, nmid)) {
                                out.order = 0;
                                out.prog_len = 0;
                                out.prog_rev_base = nullptr;
                                out.prog_rev_base_end = 0;
                                if (save_state != nullptr) save_state->stage = 0;
                                return false;
                            }
                            a[static_cast<size_t>(mid)] = nmid;
                        }
                        max_bound = kLevinsonSafetyLimit;
                    }
                    max_bound = std::max(max_bound, abs_km << 5);
                }
                a[static_cast<size_t>(m)] = Km << 5; // Q15 -> Q20

                if (save_state != nullptr && m + 1 == save_stage) {
                    std::memcpy(save_state->a.data(), a, static_cast<size_t>(save_stage) * sizeof(int64_t));
                    save_state->max_bound = max_bound;
                    save_state->stage = save_stage;
                }

                int const ord = m + 1;
                if (need_progressive && ord < P) {
                    auto &pr = out.prog_rev[static_cast<size_t>(ord)];
                    for (int j = 0; j < ord; ++j) {
                        int64_t const tap = -((a[static_cast<size_t>(j)] + q_round) >> q_shift);
                        pr[static_cast<size_t>(ord - 1 - j)] =
                            static_cast<int32_t>(std::clamp<int64_t>(tap, -16777215LL, 16777215LL));
                    }
                }
            }

            int64_t sum_abs = 0;
            int64_t max_abs = 0;
            for (int j = 0; j < P; ++j) {
                int64_t const tap = -((a[static_cast<size_t>(j)] + q_round) >> q_shift);
                int32_t const c32 = static_cast<int32_t>(std::clamp<int64_t>(tap, -16777215LL, 16777215LL));
                out.c_rev32[static_cast<size_t>(P - 1 - j)] = c32;
                int64_t const ab = std::abs(static_cast<int64_t>(c32));
                sum_abs += ab;
                max_abs = std::max(max_abs, ab);
            }
            out.sum_abs = sum_abs;
            out.max_abs = max_abs;
            build_lpc_i16_split(out);
            return true;
        }

        bool advance_levinson_state_ptr(const int32_t *q, int q_len, uint8_t grid_mode, int target_stage,
                                        LevinsonState &st) noexcept {
            int const lim = std::min(target_stage, q_len);
            if (st.stage >= lim) return true;
            auto step_update = [](int64_t base, int64_t km, int64_t other, int64_t &dst) noexcept -> bool {
                Int128 term = Int128::mul(km, other);
                term += Int128(16384LL);
                Int128 const next = Int128(base) + term.shr(15);
                if (next.exceeds_abs_limit(kLevinsonSafetyLimit)) return false;
                dst = next.to_i64();
                return true;
            };
            constexpr int64_t kFastMaxA = (1LL << 45);
#if TAK_X86_SIMD
            if (lim >= 8 && takx::simd::cpu_supports_avx2()) {
                st.stage = levinson_expand_avx2(q, grid_mode, st.stage, lim, st.a.data(), st.max_bound, nullptr, 0);
            }
#endif
            for (int m = st.stage; m < lim; ++m) {
                int64_t const Km = static_cast<int64_t>(dequant_parcor_q15(m, q[m], grid_mode));
                if (Km != 0) {
                    int64_t const abs_km = (Km < 0) ? -Km : Km;
                    int const half_m = m / 2;
                    if (st.max_bound > kFastMaxA) {
                        int64_t exact_max = 0;
                        for (int j = 0; j < m; ++j)
                            exact_max = std::max(exact_max, std::abs(st.a[static_cast<size_t>(j)]));
                        st.max_bound = exact_max;
                    }
                    if (st.max_bound <= kFastMaxA && abs_km <= 32768LL) {
                        for (int j = 0; j < half_m; ++j) {
                            int64_t const aj = st.a[static_cast<size_t>(j)];
                            int64_t const am = st.a[static_cast<size_t>(m - 1 - j)];
                            st.a[static_cast<size_t>(j)] = aj + ((Km * am + 16384LL) >> 15);
                            st.a[static_cast<size_t>(m - 1 - j)] = am + ((Km * aj + 16384LL) >> 15);
                        }
                        if ((m & 1) != 0) {
                            int64_t const amid = st.a[static_cast<size_t>(half_m)];
                            st.a[static_cast<size_t>(half_m)] = amid + ((Km * amid + 16384LL) >> 15);
                        }
                        st.max_bound = st.max_bound + ((abs_km * st.max_bound) >> 15) + 1LL;
                    } else {
                        for (int j = 0; j < half_m; ++j) {
                            int64_t const aj = st.a[static_cast<size_t>(j)];
                            int64_t const am = st.a[static_cast<size_t>(m - 1 - j)];
                            int64_t nj = 0;
                            int64_t nm = 0;
                            if (!step_update(aj, Km, am, nj) || !step_update(am, Km, aj, nm)) {
                                st.stage = 0;
                                return false;
                            }
                            st.a[static_cast<size_t>(j)] = nj;
                            st.a[static_cast<size_t>(m - 1 - j)] = nm;
                        }
                        if ((m & 1) != 0) {
                            int const mid = m / 2;
                            int64_t const amid = st.a[static_cast<size_t>(mid)];
                            int64_t nmid = 0;
                            if (!step_update(amid, Km, amid, nmid)) {
                                st.stage = 0;
                                return false;
                            }
                            st.a[static_cast<size_t>(mid)] = nmid;
                        }
                        st.max_bound = kLevinsonSafetyLimit;
                    }
                    st.max_bound = std::max(st.max_bound, abs_km << 5);
                }
                st.a[static_cast<size_t>(m)] = Km << 5;
                st.stage = m + 1;
            }
            return true;
        }

        // Advances a cached LevinsonState from `st.stage` up to `target_stage` using q[0..target_stage-1].
        bool advance_levinson_state_vec(const std::vector<int32_t> &q, uint8_t grid_mode, int target_stage,
                                        LevinsonState &st) noexcept {
            return advance_levinson_state_ptr(q.data(), static_cast<int>(q.size()), grid_mode, target_stage, st);
        }
    } // namespace

    bool advance_levinson_state(const int32_t *q, int target_stage, uint8_t grid_mode, LevinsonState &st) noexcept {
        if (q == nullptr || target_stage < 0) return false;
        return advance_levinson_state_ptr(q, target_stage, grid_mode, target_stage, st);
    }

    bool try_expand_parcor_levinson_with_prefix(const std::vector<int32_t> &q, uint8_t grid_mode, bool need_progressive,
                                                ExpandedLpc &out, int qbits, const LevinsonState *prefix) {
        return try_expand_parcor_levinson_impl(q, grid_mode, need_progressive, out, qbits, prefix, nullptr, 0);
    }

    // Exact integer Levinson-Durbin expansion (Q15 K_m -> Q20 internal -> Q13 or Q15 direct taps).
    // Uses exact 128-bit intermediate products and rejects any intermediate |a[j]| > 2^48 (kLevinsonSafetyLimit).
    bool try_expand_parcor_levinson(const std::vector<int32_t> &q, uint8_t grid_mode, bool need_progressive,
                                    ExpandedLpc &out, int qbits) {
        return try_expand_parcor_levinson_impl(q, grid_mode, need_progressive, out, qbits, nullptr, nullptr, 0);
    }

    void expand_parcor_levinson(const std::vector<int32_t> &q, uint8_t grid_mode, bool need_progressive,
                                ExpandedLpc &out, int qbits) {
        if (!try_expand_parcor_levinson(q, grid_mode, need_progressive, out, qbits)) {
            throw std::runtime_error("TAK-X PARCOR Levinson expansion overflow");
        }
    }

#if TAK_X86_SIMD
#if defined(__clang__) || defined(__GNUC__)
#define TAKX_LPC_AVX2_INLINE __attribute__((always_inline, target("avx2"))) inline
#elif defined(_MSC_VER)
#define TAKX_LPC_AVX2_INLINE __forceinline
#else
#define TAKX_LPC_AVX2_INLINE inline
#endif

    TAKX_LPC_AVX2_INLINE void madd_accum4_i64_avx2(__m256i x0, __m256i x1, __m256i x2, __m256i x3, __m256i &u01,
                                                   __m256i &u23) noexcept {
        __m256i const s0 = _mm256_srai_epi32(x0, 31);
        __m256i const s1 = _mm256_srai_epi32(x1, 31);
        __m256i const s2 = _mm256_srai_epi32(x2, 31);
        __m256i const s3 = _mm256_srai_epi32(x3, 31);
        __m256i const p0 = _mm256_add_epi64(_mm256_unpacklo_epi32(x0, s0), _mm256_unpackhi_epi32(x0, s0));
        __m256i const p1 = _mm256_add_epi64(_mm256_unpacklo_epi32(x1, s1), _mm256_unpackhi_epi32(x1, s1));
        __m256i const p2 = _mm256_add_epi64(_mm256_unpacklo_epi32(x2, s2), _mm256_unpackhi_epi32(x2, s2));
        __m256i const p3 = _mm256_add_epi64(_mm256_unpacklo_epi32(x3, s3), _mm256_unpackhi_epi32(x3, s3));
        u01 = _mm256_add_epi64(u01, _mm256_add_epi64(_mm256_unpacklo_epi64(p0, p1), _mm256_unpackhi_epi64(p0, p1)));
        u23 = _mm256_add_epi64(u23, _mm256_add_epi64(_mm256_unpacklo_epi64(p2, p3), _mm256_unpackhi_epi64(p2, p3)));
    }

    TAKX_LPC_AVX2_INLINE __m256i madd_extract4_vec_i64_avx2(__m256i u01, __m256i u23) noexcept {
        __m128i const r01 = _mm_add_epi64(_mm256_castsi256_si128(u01), _mm256_extracti128_si256(u01, 1));
        __m128i const r23 = _mm_add_epi64(_mm256_castsi256_si128(u23), _mm256_extracti128_si256(u23, 1));
        return _mm256_inserti128_si256(_mm256_castsi128_si256(r01), r23, 1);
    }

    TAKX_LPC_AVX2_INLINE __m256i hadd4_i32_to_i64_avx2(__m256i a0, __m256i a1, __m256i a2, __m256i a3) noexcept {
        __m128i const s0 = _mm_add_epi32(_mm256_castsi256_si128(a0), _mm256_extracti128_si256(a0, 1));
        __m128i const s1 = _mm_add_epi32(_mm256_castsi256_si128(a1), _mm256_extracti128_si256(a1, 1));
        __m128i const s2 = _mm_add_epi32(_mm256_castsi256_si128(a2), _mm256_extracti128_si256(a2, 1));
        __m128i const s3 = _mm_add_epi32(_mm256_castsi256_si128(a3), _mm256_extracti128_si256(a3, 1));
        return _mm256_cvtepi32_epi64(_mm_hadd_epi32(_mm_hadd_epi32(s0, s1), _mm_hadd_epi32(s2, s3)));
    }

    TAKX_LPC_AVX2_INLINE uint64_t hreduce_sum_u64_avx2(__m256i v) noexcept {
        __m128i const lo = _mm256_castsi256_si128(v);
        __m128i const hi = _mm256_extracti128_si256(v, 1);
        __m128i const s2 = _mm_add_epi64(lo, hi);
        __m128i const s1 = _mm_add_epi64(s2, _mm_srli_si128(s2, 8));
        return static_cast<uint64_t>(extract_lo_i64_avx2(s1));
    }

    TAKX_LPC_AVX2_INLINE uint64_t hreduce_or_u64_avx2(__m256i v) noexcept {
        __m128i const lo = _mm256_castsi256_si128(v);
        __m128i const hi = _mm256_extracti128_si256(v, 1);
        __m128i const o2 = _mm_or_si128(lo, hi);
        __m128i const o1 = _mm_or_si128(o2, _mm_srli_si128(o2, 8));
        return static_cast<uint64_t>(extract_lo_i64_avx2(o1));
    }

    struct ProbeSegAccum {
        static constexpr int kMaxSegs = 32;
        int total_len = 0;
        uint64_t seg_or[kMaxSegs]{};
        uint64_t seg_sum[kMaxSegs]{};

        double finish_bits() const noexcept {
            if (total_len <= 0) return 0.0;
            int const n_segs = (total_len + 127) >> 7;
            double bits = 24.0;
            uint64_t any_or = 0ULL;
            for (int s = 0; s < n_segs; ++s) {
                int const s0 = s << 7;
                int const cnt = std::min(128, total_len - s0);
                any_or |= seg_or[s];
                double const mean_abs = static_cast<double>(seg_sum[s]) / static_cast<double>(cnt);
                double const bps =
                    (mean_abs < 0.25) ? (mean_abs * 4.3 + 0.10) : (takx::det::det_log2(mean_abs + 0.30) + 2.36);
                bits += static_cast<double>(cnt) * bps + 2.0;
            }
            return (any_or == 0ULL) ? 8.0 : bits;
        }
    };

    struct FullBitsAccum {
        int total_len = 0;
        int pos_in_seg = 0;
        uint64_t cur_or = 0ULL;
        uint64_t cur_sum = 0ULL;
        uint64_t any_or = 0ULL;
        double bits = 24.0;

        void flush_seg(int cnt) noexcept {
            any_or |= cur_or;
            double const mean_abs = static_cast<double>(cur_sum) / static_cast<double>(cnt);
            double const bps =
                (mean_abs < 0.25) ? (mean_abs * 4.3 + 0.10) : (takx::det::det_log2(mean_abs + 0.30) + 2.36);
            bits += static_cast<double>(cnt) * bps + 2.0;
            cur_or = 0ULL;
            cur_sum = 0ULL;
            pos_in_seg = 0;
        }

        void add_sample(int64_t r) noexcept {
            uint64_t const ab = rans::abs_i64_u64(r);
            cur_or |= ab;
            cur_sum += ab;
            if (++pos_in_seg == 128) flush_seg(128);
        }

        double finish_bits() noexcept {
            if (total_len <= 0) return 0.0;
            if (pos_in_seg > 0) flush_seg(pos_in_seg);
            return (any_or == 0ULL) ? 8.0 : bits;
        }
    };

    TAKX_LPC_AVX2_INLINE void flush_full_seg_avx2(FullBitsAccum &acc, __m256i &vor, __m256i &vsum) noexcept {
        acc.cur_or |= hreduce_or_u64_avx2(vor);
        acc.cur_sum += hreduce_sum_u64_avx2(vsum);
        acc.flush_seg(128);
        vor = _mm256_setzero_si256();
        vsum = _mm256_setzero_si256();
    }

    TAKX_LPC_AVX2_INLINE void add_partial_full_avx2(FullBitsAccum &acc, __m256i &vor, __m256i &vsum,
                                                    int n_added) noexcept {
        acc.cur_or |= hreduce_or_u64_avx2(vor);
        acc.cur_sum += hreduce_sum_u64_avx2(vsum);
        acc.pos_in_seg += n_added;
        vor = _mm256_setzero_si256();
        vsum = _mm256_setzero_si256();
    }

    TAKX_LPC_AVX2_INLINE void flush_probe_seg_avx2(ProbeSegAccum &accum, int &cur_seg, int &cur_end, __m256i &vor,
                                                   __m256i &vsum) noexcept {
        accum.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor);
        accum.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum);
        vor = _mm256_setzero_si256();
        vsum = _mm256_setzero_si256();
        ++cur_seg;
        cur_end += 128;
    }

    template <bool HasClamp>
    TAKX_LPC_AVX2_INLINE void emit_res4_accum_avx2(__m256i psum4, const int64_t *__restrict raw_p, int rshift,
                                                   __m256i vsign, __m256i vsign_sh, __m256i vclo, __m256i vchi,
                                                   __m256i v_2p38, __m256i v_lim_xor, __m256i &vovf, __m256i &vor,
                                                   __m256i &vsum) noexcept {
        __m256i pred = (rshift > 0)
                           ? _mm256_sub_epi64(_mm256_srli_epi64(_mm256_xor_si256(psum4, vsign), rshift), vsign_sh)
                           : psum4;
        if constexpr (HasClamp) {
            __m256i const m_lo = _mm256_cmpgt_epi64(vclo, pred);
            pred = _mm256_blendv_epi8(pred, vclo, m_lo);
            __m256i const m_hi = _mm256_cmpgt_epi64(pred, vchi);
            pred = _mm256_blendv_epi8(pred, vchi, m_hi);
        }
        __m256i const vr = _mm256_sub_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(raw_p)), pred);
        __m256i const vchk = _mm256_xor_si256(_mm256_add_epi64(vr, v_2p38), vsign);
        vovf = _mm256_or_si256(vovf, _mm256_cmpgt_epi64(vchk, v_lim_xor));
        __m256i const vmask = _mm256_cmpgt_epi64(_mm256_setzero_si256(), vr);
        __m256i const vab = _mm256_sub_epi64(_mm256_xor_si256(vr, vmask), vmask);
        vor = _mm256_or_si256(vor, vab);
        vsum = _mm256_add_epi64(vsum, vab);
    }

    template <bool HasClamp>
    TAKX_LPC_AVX2_INLINE void emit_res4_avx2(__m256i psum4, const int64_t *__restrict raw_p, int64_t *__restrict e_p,
                                             int rshift, __m256i vsign, __m256i vsign_sh, __m256i vclo, __m256i vchi,
                                             __m256i v_2p38, __m256i v_lim_xor, __m256i &vovf) noexcept {
        __m256i pred = (rshift > 0)
                           ? _mm256_sub_epi64(_mm256_srli_epi64(_mm256_xor_si256(psum4, vsign), rshift), vsign_sh)
                           : psum4;
        if constexpr (HasClamp) {
            __m256i const m_lo = _mm256_cmpgt_epi64(vclo, pred);
            pred = _mm256_blendv_epi8(pred, vclo, m_lo);
            __m256i const m_hi = _mm256_cmpgt_epi64(pred, vchi);
            pred = _mm256_blendv_epi8(pred, vchi, m_hi);
        }
        __m256i const vr = _mm256_sub_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(raw_p)), pred);
        __m256i const vchk = _mm256_xor_si256(_mm256_add_epi64(vr, v_2p38), vsign);
        vovf = _mm256_or_si256(vovf, _mm256_cmpgt_epi64(vchk, v_lim_xor));
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(e_p), vr);
    }

    inline bool split12_faster_than_i32(const ExpandedLpc &lpc) noexcept {
        int const n_blks = (lpc.order + 15) >> 4;
        return lpc.fits_c_split && lpc.order >= 16 && std::popcount(lpc.c_hi_blk_mask) * 2 <= n_blks;
    }

    TAKX_LPC_AVX2_INLINE void lpc_hi_blk_dot8_i16_avx2(const int16_t *__restrict r0, const int16_t *__restrict chi,
                                                       uint16_t hi_mask, bool sum_fit, bool lane_fit, __m256i &out03,
                                                       __m256i &out47) noexcept {
        uint32_t m = hi_mask;
        if (lane_fit) {
            if ((hi_mask & (hi_mask - 1u)) == 0u) {
                int const j = std::countr_zero(m) << 4;
                __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(chi + j));
                const int16_t *rj = r0 + j;
                __m256i const a0 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf);
                __m256i const a1 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf);
                __m256i const a2 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf);
                __m256i const a3 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf);
                __m256i const a4 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vf);
                __m256i const a5 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vf);
                __m256i const a6 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vf);
                __m256i const a7 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vf);
                if (sum_fit) {
                    out03 = hadd4_i32_to_i64_avx2(a0, a1, a2, a3);
                    out47 = hadd4_i32_to_i64_avx2(a4, a5, a6, a7);
                } else {
                    __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                    __m256i u45 = _mm256_setzero_si256(), u67 = _mm256_setzero_si256();
                    madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
                    madd_accum4_i64_avx2(a4, a5, a6, a7, u45, u67);
                    out03 = madd_extract4_vec_i64_avx2(u01, u23);
                    out47 = madd_extract4_vec_i64_avx2(u45, u67);
                }
                return;
            }
            __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
            __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
            __m256i a4 = _mm256_setzero_si256(), a5 = _mm256_setzero_si256();
            __m256i a6 = _mm256_setzero_si256(), a7 = _mm256_setzero_si256();
            while (m != 0u) {
                int const blk = std::countr_zero(m);
                m &= m - 1u;
                int const j = blk << 4;
                __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(chi + j));
                const int16_t *rj = r0 + j;
                a0 = _mm256_add_epi32(
                    a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf));
                a1 = _mm256_add_epi32(
                    a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf));
                a2 = _mm256_add_epi32(
                    a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf));
                a3 = _mm256_add_epi32(
                    a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf));
                a4 = _mm256_add_epi32(
                    a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vf));
                a5 = _mm256_add_epi32(
                    a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vf));
                a6 = _mm256_add_epi32(
                    a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vf));
                a7 = _mm256_add_epi32(
                    a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vf));
            }
            if (sum_fit) {
                out03 = hadd4_i32_to_i64_avx2(a0, a1, a2, a3);
                out47 = hadd4_i32_to_i64_avx2(a4, a5, a6, a7);
            } else {
                __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                __m256i u45 = _mm256_setzero_si256(), u67 = _mm256_setzero_si256();
                madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
                madd_accum4_i64_avx2(a4, a5, a6, a7, u45, u67);
                out03 = madd_extract4_vec_i64_avx2(u01, u23);
                out47 = madd_extract4_vec_i64_avx2(u45, u67);
            }
            return;
        }
        __m256i uh01 = _mm256_setzero_si256(), uh23 = _mm256_setzero_si256();
        __m256i uh45 = _mm256_setzero_si256(), uh67 = _mm256_setzero_si256();
        while (m != 0u) {
            int const blk = std::countr_zero(m);
            m &= m - 1u;
            int const j = blk << 4;
            __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(chi + j));
            const int16_t *rj = r0 + j;
            madd_accum4_i64_avx2(_mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf),
                                 _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf),
                                 _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf),
                                 _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf),
                                 uh01, uh23);
            madd_accum4_i64_avx2(_mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vf),
                                 _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vf),
                                 _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vf),
                                 _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vf),
                                 uh45, uh67);
        }
        out03 = madd_extract4_vec_i64_avx2(uh01, uh23);
        out47 = madd_extract4_vec_i64_avx2(uh45, uh67);
    }

    TAKX_LPC_AVX2_INLINE __m256i lpc_hi_blk_dot4_i16_avx2(const int16_t *__restrict r0, const int16_t *__restrict chi,
                                                          uint16_t hi_mask, bool sum_fit, bool lane_fit) noexcept {
        uint32_t m = hi_mask;
        if (lane_fit) {
            if ((hi_mask & (hi_mask - 1u)) == 0u) {
                int const j = std::countr_zero(m) << 4;
                __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(chi + j));
                const int16_t *rj = r0 + j;
                __m256i const a0 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf);
                __m256i const a1 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf);
                __m256i const a2 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf);
                __m256i const a3 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf);
                if (sum_fit) return hadd4_i32_to_i64_avx2(a0, a1, a2, a3);
                __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
                return madd_extract4_vec_i64_avx2(u01, u23);
            }
            __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
            __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
            while (m != 0u) {
                int const blk = std::countr_zero(m);
                m &= m - 1u;
                int const j = blk << 4;
                __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(chi + j));
                const int16_t *rj = r0 + j;
                a0 = _mm256_add_epi32(
                    a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf));
                a1 = _mm256_add_epi32(
                    a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf));
                a2 = _mm256_add_epi32(
                    a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf));
                a3 = _mm256_add_epi32(
                    a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf));
            }
            if (sum_fit) return hadd4_i32_to_i64_avx2(a0, a1, a2, a3);
            __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
            madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
            return madd_extract4_vec_i64_avx2(u01, u23);
        }
        __m256i uh01 = _mm256_setzero_si256(), uh23 = _mm256_setzero_si256();
        while (m != 0u) {
            int const blk = std::countr_zero(m);
            m &= m - 1u;
            int const j = blk << 4;
            __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(chi + j));
            const int16_t *rj = r0 + j;
            madd_accum4_i64_avx2(_mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf),
                                 _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf),
                                 _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf),
                                 _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf),
                                 uh01, uh23);
        }
        return madd_extract4_vec_i64_avx2(uh01, uh23);
    }

    TAKX_LPC_AVX2_INLINE void lpc_hi_blk_dot4_pair_i16_avx2(const int16_t *__restrict r0,
                                                            const int16_t *__restrict chi_a,
                                                            const int16_t *__restrict chi_b, uint16_t hi_mask,
                                                            bool sum_fit_a, bool lane_fit_a, bool sum_fit_b,
                                                            bool lane_fit_b, __m256i &out_a, __m256i &out_b) noexcept {
        if (lane_fit_a && lane_fit_b) {
            __m256i a0, a1, a2, a3, b0, b1, b2, b3;
            uint32_t m = hi_mask;
            if ((hi_mask & (hi_mask - 1u)) == 0u) {
                int const j = std::countr_zero(m) << 4;
                __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(chi_a + j));
                __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(chi_b + j));
                const int16_t *rj = r0 + j;
                __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                a0 = _mm256_madd_epi16(x, vfa);
                b0 = _mm256_madd_epi16(x, vfb);
                x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                a1 = _mm256_madd_epi16(x, vfa);
                b1 = _mm256_madd_epi16(x, vfb);
                x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                a2 = _mm256_madd_epi16(x, vfa);
                b2 = _mm256_madd_epi16(x, vfb);
                x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                a3 = _mm256_madd_epi16(x, vfa);
                b3 = _mm256_madd_epi16(x, vfb);
            } else {
                a0 = _mm256_setzero_si256();
                a1 = _mm256_setzero_si256();
                a2 = _mm256_setzero_si256();
                a3 = _mm256_setzero_si256();
                b0 = _mm256_setzero_si256();
                b1 = _mm256_setzero_si256();
                b2 = _mm256_setzero_si256();
                b3 = _mm256_setzero_si256();
                while (m != 0u) {
                    int const blk = std::countr_zero(m);
                    m &= m - 1u;
                    int const j = blk << 4;
                    __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(chi_a + j));
                    __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(chi_b + j));
                    const int16_t *rj = r0 + j;
                    __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                    a0 = _mm256_add_epi32(a0, _mm256_madd_epi16(x, vfa));
                    b0 = _mm256_add_epi32(b0, _mm256_madd_epi16(x, vfb));
                    x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                    a1 = _mm256_add_epi32(a1, _mm256_madd_epi16(x, vfa));
                    b1 = _mm256_add_epi32(b1, _mm256_madd_epi16(x, vfb));
                    x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                    a2 = _mm256_add_epi32(a2, _mm256_madd_epi16(x, vfa));
                    b2 = _mm256_add_epi32(b2, _mm256_madd_epi16(x, vfb));
                    x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                    a3 = _mm256_add_epi32(a3, _mm256_madd_epi16(x, vfa));
                    b3 = _mm256_add_epi32(b3, _mm256_madd_epi16(x, vfb));
                }
            }
            if (sum_fit_a) {
                out_a = hadd4_i32_to_i64_avx2(a0, a1, a2, a3);
            } else {
                __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
                out_a = madd_extract4_vec_i64_avx2(u01, u23);
            }
            if (sum_fit_b) {
                out_b = hadd4_i32_to_i64_avx2(b0, b1, b2, b3);
            } else {
                __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                madd_accum4_i64_avx2(b0, b1, b2, b3, u01, u23);
                out_b = madd_extract4_vec_i64_avx2(u01, u23);
            }
            return;
        }
        out_a = lpc_hi_blk_dot4_i16_avx2(r0, chi_a, hi_mask, sum_fit_a, lane_fit_a);
        out_b = lpc_hi_blk_dot4_i16_avx2(r0, chi_b, hi_mask, sum_fit_b, lane_fit_b);
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    bool lpc_fwd_i16_avx2_core(const int16_t *__restrict hist_x16, const int64_t *__restrict raw_x, int count,
                               const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp, int64_t *__restrict e_out,
                               int32_t max_ab = 32768) noexcept {
        int const P = lpc.order;
        int const qbits = lpc.qbits;
        bool const use_c_split = lpc.fits_c_split;
        uint16_t const hi_mask = use_c_split ? lpc.c_hi_blk_mask : uint16_t{0u};
        int const n_ovf = use_c_split ? 0 : lpc.n_ovf;
        int const p_pad = (P + 15) & ~15;
        alignas(32) int16_t local_fpad[256];
        LpcLaneChunk local_lane_chunks[16];
        const int16_t *fpad = use_c_split ? lpc.c_lo16.data() : lpc.c_rev16.data();
        const int16_t *chipad = lpc.c_hi16.data();
        const LpcLaneChunk *lchunks =
            (use_c_split && hi_mask != 0u) ? lpc.clo_lane_chunks.data() : lpc.lane_chunks.data();
        int n_lchunks = use_c_split ? lpc.n_clo_lane_chunks : lpc.n_lane_chunks;
        int64_t sum_abs_c16 = use_c_split ? lpc.sum_abs_clo16 : lpc.sum_abs_c16;
        if (n_lchunks <= 0) {
            std::memcpy(local_fpad, fpad, static_cast<size_t>(P) * sizeof(int16_t));
            std::memset(local_fpad + P, 0, static_cast<size_t>(p_pad - P) * sizeof(int16_t));
            n_lchunks = build_lpc_i16_lane_chunks(local_fpad, p_pad, local_lane_chunks);
            sum_abs_c16 = 0;
            for (int j = 0; j < P; ++j) sum_abs_c16 += std::abs(static_cast<int64_t>(local_fpad[j]));
            fpad = local_fpad;
            lchunks = local_lane_chunks;
        }
        bool const sum_fits_i32 = (static_cast<int64_t>(max_ab) * sum_abs_c16 <= 2140000000LL);
        bool const lane_fits_i32 =
            use_c_split && (static_cast<int64_t>(max_ab) * lpc.max_lane_sum_clo16 <= 2140000000LL);
        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        int64_t const clo = clamp.lo, chi = clamp.hi;
        __m256i const vbias = _mm256_set1_epi64x(bias);
        __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
        __m256i const vsign_sh = _mm256_set1_epi64x((rshift > 0) ? (1LL << (63 - rshift)) : 0LL);
        __m256i const vclo = _mm256_set1_epi64x(clo);
        __m256i const vchi = _mm256_set1_epi64x(chi);
        __m256i const v_2p38 = _mm256_set1_epi64x(1LL << 38);
        __m256i const v_lim_xor = _mm256_set1_epi64x(static_cast<int64_t>((2ULL << 38) ^ 0x8000000000000000ULL));
        __m256i vovf = _mm256_setzero_si256();
        bool ovf = false;

        int i = 0;
        for (; i + 7 < count; i += 8) {
            const int16_t *r0 = hist_x16 + i;
            __m256i p03 = vbias;
            __m256i p47 = vbias;
            if (sum_fits_i32 || lane_fits_i32 || n_lchunks == 1) {
                __m256i a0 = _mm256_setzero_si256();
                __m256i a1 = _mm256_setzero_si256();
                __m256i a2 = _mm256_setzero_si256();
                __m256i a3 = _mm256_setzero_si256();
                __m256i a4 = _mm256_setzero_si256();
                __m256i a5 = _mm256_setzero_si256();
                __m256i a6 = _mm256_setzero_si256();
                __m256i a7 = _mm256_setzero_si256();
                for (int j = 0; j < p_pad; j += 16) {
                    __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                    const int16_t *rj = r0 + j;
                    a0 = _mm256_add_epi32(
                        a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf));
                    a1 = _mm256_add_epi32(
                        a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf));
                    a2 = _mm256_add_epi32(
                        a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf));
                    a3 = _mm256_add_epi32(
                        a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf));
                    a4 = _mm256_add_epi32(
                        a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vf));
                    a5 = _mm256_add_epi32(
                        a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vf));
                    a6 = _mm256_add_epi32(
                        a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vf));
                    a7 = _mm256_add_epi32(
                        a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vf));
                }
                if (sum_fits_i32) {
                    p03 = _mm256_add_epi64(p03, hadd4_i32_to_i64_avx2(a0, a1, a2, a3));
                    p47 = _mm256_add_epi64(p47, hadd4_i32_to_i64_avx2(a4, a5, a6, a7));
                } else {
                    __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                    __m256i u45 = _mm256_setzero_si256(), u67 = _mm256_setzero_si256();
                    madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
                    madd_accum4_i64_avx2(a4, a5, a6, a7, u45, u67);
                    p03 = _mm256_add_epi64(p03, madd_extract4_vec_i64_avx2(u01, u23));
                    p47 = _mm256_add_epi64(p47, madd_extract4_vec_i64_avx2(u45, u67));
                }
            } else {
                __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                __m256i u45 = _mm256_setzero_si256(), u67 = _mm256_setzero_si256();
                for (int c = 0; c < n_lchunks; ++c) {
                    __m256i a0 = _mm256_setzero_si256();
                    __m256i a1 = _mm256_setzero_si256();
                    __m256i a2 = _mm256_setzero_si256();
                    __m256i a3 = _mm256_setzero_si256();
                    __m256i a4 = _mm256_setzero_si256();
                    __m256i a5 = _mm256_setzero_si256();
                    __m256i a6 = _mm256_setzero_si256();
                    __m256i a7 = _mm256_setzero_si256();
                    for (int j = lchunks[c].j0; j < lchunks[c].j1; j += 16) {
                        __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                        const int16_t *rj = r0 + j;
                        a0 = _mm256_add_epi32(
                            a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf));
                        a1 = _mm256_add_epi32(
                            a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf));
                        a2 = _mm256_add_epi32(
                            a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf));
                        a3 = _mm256_add_epi32(
                            a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf));
                        a4 = _mm256_add_epi32(
                            a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vf));
                        a5 = _mm256_add_epi32(
                            a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vf));
                        a6 = _mm256_add_epi32(
                            a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vf));
                        a7 = _mm256_add_epi32(
                            a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vf));
                    }
                    madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
                    madd_accum4_i64_avx2(a4, a5, a6, a7, u45, u67);
                }
                p03 = _mm256_add_epi64(p03, madd_extract4_vec_i64_avx2(u01, u23));
                p47 = _mm256_add_epi64(p47, madd_extract4_vec_i64_avx2(u45, u67));
            }
            if (hi_mask != 0u) {
                bool const hsf = (static_cast<int64_t>(max_ab) * lpc.sum_abs_chi16 <= 2140000000LL);
                bool const hlf = hsf || (static_cast<int64_t>(max_ab) * lpc.max_lane_sum_chi16 <= 2140000000LL);
                __m256i h03, h47;
                lpc_hi_blk_dot8_i16_avx2(r0, chipad, hi_mask, hsf, hlf, h03, h47);
                p03 = _mm256_add_epi64(p03, _mm256_slli_epi64(h03, 15));
                p47 = _mm256_add_epi64(p47, _mm256_slli_epi64(h47, 15));
            } else if (n_ovf > 0) {
                for (int u = 0; u < n_ovf; ++u) {
                    int const oi = lpc.ovf_idx[static_cast<size_t>(u)];
                    __m256i const vrem = _mm256_set1_epi64x(static_cast<int64_t>(lpc.ovf_rem[static_cast<size_t>(u)]));
                    const int16_t *rp = r0 + oi;
                    __m256i const x03 = _mm256_cvtepi16_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(rp)));
                    __m256i const x47 =
                        _mm256_cvtepi16_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(rp + 4)));
                    p03 = _mm256_add_epi64(p03, _mm256_mul_epi32(vrem, x03));
                    p47 = _mm256_add_epi64(p47, _mm256_mul_epi32(vrem, x47));
                }
            }
            emit_res4_avx2<HasClamp>(p03, raw_x + i, e_out + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                     vovf);
            emit_res4_avx2<HasClamp>(p47, raw_x + i + 4, e_out + i + 4, rshift, vsign, vsign_sh, vclo, vchi, v_2p38,
                                     v_lim_xor, vovf);
        }
        for (; i + 3 < count; i += 4) {
            const int16_t *r0 = hist_x16 + i;
            __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
            for (int c = 0; c < n_lchunks; ++c) {
                __m256i a0 = _mm256_setzero_si256();
                __m256i a1 = _mm256_setzero_si256();
                __m256i a2 = _mm256_setzero_si256();
                __m256i a3 = _mm256_setzero_si256();
                for (int j = lchunks[c].j0; j < lchunks[c].j1; j += 16) {
                    __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                    const int16_t *rj = r0 + j;
                    a0 = _mm256_add_epi32(
                        a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf));
                    a1 = _mm256_add_epi32(
                        a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf));
                    a2 = _mm256_add_epi32(
                        a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf));
                    a3 = _mm256_add_epi32(
                        a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf));
                }
                madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
            }
            __m256i p03 = _mm256_add_epi64(vbias, madd_extract4_vec_i64_avx2(u01, u23));
            if (hi_mask != 0u) {
                bool const hsf = (static_cast<int64_t>(max_ab) * lpc.sum_abs_chi16 <= 2140000000LL);
                bool const hlf = hsf || (static_cast<int64_t>(max_ab) * lpc.max_lane_sum_chi16 <= 2140000000LL);
                __m256i const h03 = lpc_hi_blk_dot4_i16_avx2(r0, chipad, hi_mask, hsf, hlf);
                p03 = _mm256_add_epi64(p03, _mm256_slli_epi64(h03, 15));
            } else if (n_ovf > 0) {
                for (int u = 0; u < n_ovf; ++u) {
                    int const oi = lpc.ovf_idx[static_cast<size_t>(u)];
                    __m256i const vrem = _mm256_set1_epi64x(static_cast<int64_t>(lpc.ovf_rem[static_cast<size_t>(u)]));
                    __m256i const x03 =
                        _mm256_cvtepi16_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(r0 + oi)));
                    p03 = _mm256_add_epi64(p03, _mm256_mul_epi32(vrem, x03));
                }
            }
            emit_res4_avx2<HasClamp>(p03, raw_x + i, e_out + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                     vovf);
        }
        if (!_mm256_testz_si256(vovf, vovf)) ovf = true;
        const int32_t *cr32 = lpc.c_rev32.data();
        for (; i < count; ++i) {
            const int16_t *r0 = hist_x16 + i;
            int64_t v = bias;
            for (int j = 0; j < P; ++j) v += static_cast<int64_t>(cr32[j]) * static_cast<int64_t>(r0[j]);
            int64_t pred = v >> rshift;
            if constexpr (HasClamp) pred = std::clamp(pred, clo, chi);
            int64_t const r = raw_x[i] - pred;
            if (residual_exceeds_38(r)) ovf = true;
            e_out[i] = r;
        }
        return !ovf;
    }

    inline bool lpc_fwd_i16_avx2(const int16_t *__restrict hist_x16, const int64_t *__restrict raw_x, int count,
                                 const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp, int64_t *__restrict e_out,
                                 int32_t max_ab = 32768) noexcept {
        return clamp.active ? lpc_fwd_i16_avx2_core<true>(hist_x16, raw_x, count, lpc, dshift, clamp, e_out, max_ab)
                            : lpc_fwd_i16_avx2_core<false>(hist_x16, raw_x, count, lpc, dshift, clamp, e_out, max_ab);
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    bool lpc_inv_i16_avx2(int64_t *__restrict full_dst, int start_gi, int end_gi, const ExpandedLpc &lpc, int qbits,
                          int dshift, const RangeClamp &clamp) {
        int const P = lpc.order;
        if (P < 5 || P > 256 || !lpc.fits_i16) return false;
        const int16_t *c_rev16 = lpc.c_rev16.data();
        const int32_t *c_rev32 = lpc.c_rev32.data();
        int const n_ovf = lpc.n_ovf;
        int const p_pad = (P + 15) & ~15;

        // Stack-resident 8 KiB ring buffer (avoids per-subframe heap allocation).
        constexpr int kHistCap = 4096;
        alignas(32) int16_t hist[kHistCap]{};
        for (int j = 0; j < P; ++j) {
            int64_t const hv = full_dst[start_gi - P + j] >> dshift;
            if (hv < -32768LL || hv > 32767LL) return false;
            hist[j] = static_cast<int16_t>(hv);
        }

        alignas(32) int16_t local_fpad[256];
        LpcChunk local_chunks[16];
        const int16_t *fpad = c_rev16;
        const LpcChunk *chunks = lpc.chunks.data();
        int n_chunks = lpc.n_chunks;
        if (n_chunks <= 0) {
            std::memcpy(local_fpad, c_rev16, static_cast<size_t>(P) * sizeof(int16_t));
            std::memset(local_fpad + P, 0, static_cast<size_t>(p_pad - P) * sizeof(int16_t));
            n_chunks = build_lpc_i16_chunks(local_fpad, p_pad, local_chunks);
            fpad = local_fpad;
            chunks = local_chunks;
        }
        bool const single_i32_chunk = (n_chunks == 1 && !chunks[0].wide64);

        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        // Use FULL int64_t c_rev32 taps for triangular lookahead so Q15 taps > 32767 are exact.
        int64_t const f1 = (P >= 1) ? static_cast<int64_t>(c_rev32[P - 1]) : 0LL;
        int64_t const f2 = (P >= 2) ? static_cast<int64_t>(c_rev32[P - 2]) : 0LL;
        int64_t const f3 = (P >= 3) ? static_cast<int64_t>(c_rev32[P - 3]) : 0LL;
        int64_t const f4 = (P >= 4) ? static_cast<int64_t>(c_rev32[P - 4]) : 0LL;
        int64_t const f5 = (P >= 5) ? static_cast<int64_t>(c_rev32[P - 5]) : 0LL;
        int64_t const f6 = (P >= 6) ? static_cast<int64_t>(c_rev32[P - 6]) : 0LL;
        int64_t const f7 = (P >= 7) ? static_cast<int64_t>(c_rev32[P - 7]) : 0LL;

        int const y = kHistCap - p_pad - 32;
        int gi = start_gi;
        int rem = end_gi - start_gi;
        __m128i const v_zero128 = _mm_setzero_si128();
        bool const need_extra_zero = (p_pad > P);

        auto finish_scalar_fallback = [&](int from_gi) {
            for (int g = from_gi; g < end_gi; ++g) {
                Int128 sum(bias);
                const int64_t *xp = full_dst + (g - P);
                for (int m = 0; m < P; ++m) sum.add_mul(static_cast<int64_t>(c_rev32[m]), xp[m] >> dshift);
                full_dst[g] = lpc_finish_sample_i128<HasClamp>(full_dst[g], sum, rshift, clamp);
            }
        };

        while (rem > 0) {
            int const tmp = std::min(y, rem);
            int i = 0;
            for (; i + 7 < tmp; i += 8) {
                _mm_storeu_si128(reinterpret_cast<__m128i *>(hist + i + P), v_zero128);
                if (need_extra_zero) {
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(hist + i + P + 8), v_zero128);
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(hist + i + P + 16), v_zero128);
                }
                const int16_t *r0 = hist + i;
                alignas(16) int64_t p[8] = {bias, bias, bias, bias, bias, bias, bias, bias};

                if (single_i32_chunk) {
                    __m256i a0 = _mm256_setzero_si256();
                    __m256i a1 = _mm256_setzero_si256();
                    __m256i a2 = _mm256_setzero_si256();
                    __m256i a3 = _mm256_setzero_si256();
                    __m256i a4 = _mm256_setzero_si256();
                    __m256i a5 = _mm256_setzero_si256();
                    __m256i a6 = _mm256_setzero_si256();
                    __m256i a7 = _mm256_setzero_si256();
                    for (int j = 0; j < p_pad; j += 16) {
                        __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                        a0 = _mm256_add_epi32(
                            a0,
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 0)), vf));
                        a1 = _mm256_add_epi32(
                            a1,
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 1)), vf));
                        a2 = _mm256_add_epi32(
                            a2,
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 2)), vf));
                        a3 = _mm256_add_epi32(
                            a3,
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 3)), vf));
                        a4 = _mm256_add_epi32(
                            a4,
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 4)), vf));
                        a5 = _mm256_add_epi32(
                            a5,
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 5)), vf));
                        a6 = _mm256_add_epi32(
                            a6,
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 6)), vf));
                        a7 = _mm256_add_epi32(
                            a7,
                            _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 7)), vf));
                    }
                    __m128i const s0 = _mm_add_epi32(_mm256_castsi256_si128(a0), _mm256_extracti128_si256(a0, 1));
                    __m128i const s1 = _mm_add_epi32(_mm256_castsi256_si128(a1), _mm256_extracti128_si256(a1, 1));
                    __m128i const s2 = _mm_add_epi32(_mm256_castsi256_si128(a2), _mm256_extracti128_si256(a2, 1));
                    __m128i const s3 = _mm_add_epi32(_mm256_castsi256_si128(a3), _mm256_extracti128_si256(a3, 1));
                    __m128i const s4 = _mm_add_epi32(_mm256_castsi256_si128(a4), _mm256_extracti128_si256(a4, 1));
                    __m128i const s5 = _mm_add_epi32(_mm256_castsi256_si128(a5), _mm256_extracti128_si256(a5, 1));
                    __m128i const s6 = _mm_add_epi32(_mm256_castsi256_si128(a6), _mm256_extracti128_si256(a6, 1));
                    __m128i const s7 = _mm_add_epi32(_mm256_castsi256_si128(a7), _mm256_extracti128_si256(a7, 1));
                    alignas(16) int32_t v32[8];
                    _mm_store_si128(reinterpret_cast<__m128i *>(v32),
                                    _mm_hadd_epi32(_mm_hadd_epi32(s0, s1), _mm_hadd_epi32(s2, s3)));
                    _mm_store_si128(reinterpret_cast<__m128i *>(v32 + 4),
                                    _mm_hadd_epi32(_mm_hadd_epi32(s4, s5), _mm_hadd_epi32(s6, s7)));
                    for (int k = 0; k < 8; ++k) p[k] += static_cast<int64_t>(v32[k]);
                } else {
                    for (int c = 0; c < n_chunks; ++c) {
                        if (chunks[c].wide64) {
                            int const j = chunks[c].j0;
                            __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                            hsum4_madd_i64_add_avx2(
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 0)),
                                                  vf),
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 1)),
                                                  vf),
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 2)),
                                                  vf),
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 3)),
                                                  vf),
                                p);
                            hsum4_madd_i64_add_avx2(
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 4)),
                                                  vf),
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 5)),
                                                  vf),
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 6)),
                                                  vf),
                                _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 7)),
                                                  vf),
                                p + 4);
                        } else {
                            __m256i a0 = _mm256_setzero_si256();
                            __m256i a1 = _mm256_setzero_si256();
                            __m256i a2 = _mm256_setzero_si256();
                            __m256i a3 = _mm256_setzero_si256();
                            __m256i a4 = _mm256_setzero_si256();
                            __m256i a5 = _mm256_setzero_si256();
                            __m256i a6 = _mm256_setzero_si256();
                            __m256i a7 = _mm256_setzero_si256();
                            for (int j = chunks[c].j0; j < chunks[c].j1; j += 16) {
                                __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                                a0 = _mm256_add_epi32(
                                    a0, _mm256_madd_epi16(
                                            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 0)), vf));
                                a1 = _mm256_add_epi32(
                                    a1, _mm256_madd_epi16(
                                            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 1)), vf));
                                a2 = _mm256_add_epi32(
                                    a2, _mm256_madd_epi16(
                                            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 2)), vf));
                                a3 = _mm256_add_epi32(
                                    a3, _mm256_madd_epi16(
                                            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 3)), vf));
                                a4 = _mm256_add_epi32(
                                    a4, _mm256_madd_epi16(
                                            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 4)), vf));
                                a5 = _mm256_add_epi32(
                                    a5, _mm256_madd_epi16(
                                            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 5)), vf));
                                a6 = _mm256_add_epi32(
                                    a6, _mm256_madd_epi16(
                                            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 6)), vf));
                                a7 = _mm256_add_epi32(
                                    a7, _mm256_madd_epi16(
                                            _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 7)), vf));
                            }
                            __m128i const s0 =
                                _mm_add_epi32(_mm256_castsi256_si128(a0), _mm256_extracti128_si256(a0, 1));
                            __m128i const s1 =
                                _mm_add_epi32(_mm256_castsi256_si128(a1), _mm256_extracti128_si256(a1, 1));
                            __m128i const s2 =
                                _mm_add_epi32(_mm256_castsi256_si128(a2), _mm256_extracti128_si256(a2, 1));
                            __m128i const s3 =
                                _mm_add_epi32(_mm256_castsi256_si128(a3), _mm256_extracti128_si256(a3, 1));
                            __m128i const s4 =
                                _mm_add_epi32(_mm256_castsi256_si128(a4), _mm256_extracti128_si256(a4, 1));
                            __m128i const s5 =
                                _mm_add_epi32(_mm256_castsi256_si128(a5), _mm256_extracti128_si256(a5, 1));
                            __m128i const s6 =
                                _mm_add_epi32(_mm256_castsi256_si128(a6), _mm256_extracti128_si256(a6, 1));
                            __m128i const s7 =
                                _mm_add_epi32(_mm256_castsi256_si128(a7), _mm256_extracti128_si256(a7, 1));
                            alignas(16) int32_t v32[8];
                            _mm_store_si128(reinterpret_cast<__m128i *>(v32),
                                            _mm_hadd_epi32(_mm_hadd_epi32(s0, s1), _mm_hadd_epi32(s2, s3)));
                            _mm_store_si128(reinterpret_cast<__m128i *>(v32 + 4),
                                            _mm_hadd_epi32(_mm_hadd_epi32(s4, s5), _mm_hadd_epi32(s6, s7)));
                            for (int k = 0; k < 8; ++k) p[k] += static_cast<int64_t>(v32[k]);
                        }
                    }
                }

                // Exact fixup for the 0..4 Q15 taps whose |c_rev32| > 32767 (hist[i+P..i+P+7] is zeroed).
                for (int u = 0; u < n_ovf; ++u) {
                    int const oi = lpc.ovf_idx[static_cast<size_t>(u)];
                    int64_t const orem = static_cast<int64_t>(lpc.ovf_rem[static_cast<size_t>(u)]);
                    const int16_t *rp = r0 + oi;
                    p[0] += orem * static_cast<int64_t>(rp[0]);
                    p[1] += orem * static_cast<int64_t>(rp[1]);
                    p[2] += orem * static_cast<int64_t>(rp[2]);
                    p[3] += orem * static_cast<int64_t>(rp[3]);
                    p[4] += orem * static_cast<int64_t>(rp[4]);
                    p[5] += orem * static_cast<int64_t>(rp[5]);
                    p[6] += orem * static_cast<int64_t>(rp[6]);
                    p[7] += orem * static_cast<int64_t>(rp[7]);
                }

                auto step_k = [&](int k, int64_t &nr_out) -> bool {
                    int64_t pred = p[k] >> rshift;
                    if constexpr (HasClamp) pred = std::clamp(pred, clamp.lo, clamp.hi);
                    int64_t const sample = full_dst[gi + k] + pred;
                    int64_t const s_sh = sample >> dshift;
                    if (static_cast<uint64_t>(s_sh) + 32768ULL > 65535ULL) [[unlikely]] {
                        if (exceeds_safety_limit(sample, kSampleSafetyLimit))
                            throw std::runtime_error("TAK-X dense LPC IIR overflow");
                        full_dst[gi + k] = sample;
                        finish_scalar_fallback(gi + k + 1);
                        return false;
                    }
                    full_dst[gi + k] = sample;
                    hist[i + P + k] = static_cast<int16_t>(s_sh);
                    nr_out = s_sh;
                    return true;
                };

                int64_t nr = 0;
                if (!step_k(0, nr)) return true;
                p[1] += nr * f1;
                p[2] += nr * f2;
                p[3] += nr * f3;
                p[4] += nr * f4;
                p[5] += nr * f5;
                p[6] += nr * f6;
                p[7] += nr * f7;

                if (!step_k(1, nr)) return true;
                p[2] += nr * f1;
                p[3] += nr * f2;
                p[4] += nr * f3;
                p[5] += nr * f4;
                p[6] += nr * f5;
                p[7] += nr * f6;

                if (!step_k(2, nr)) return true;
                p[3] += nr * f1;
                p[4] += nr * f2;
                p[5] += nr * f3;
                p[6] += nr * f4;
                p[7] += nr * f5;

                if (!step_k(3, nr)) return true;
                p[4] += nr * f1;
                p[5] += nr * f2;
                p[6] += nr * f3;
                p[7] += nr * f4;

                if (!step_k(4, nr)) return true;
                p[5] += nr * f1;
                p[6] += nr * f2;
                p[7] += nr * f3;

                if (!step_k(5, nr)) return true;
                p[6] += nr * f1;
                p[7] += nr * f2;

                if (!step_k(6, nr)) return true;
                p[7] += nr * f1;

                if (!step_k(7, nr)) return true;
                gi += 8;
            }
            for (; i < tmp; ++i) {
                int64_t sum = bias;
                const int16_t *r0 = hist + i;
                for (int m = 0; m < P; ++m) sum += static_cast<int64_t>(c_rev32[m]) * static_cast<int64_t>(r0[m]);
                int64_t pred = sum >> rshift;
                if constexpr (HasClamp) pred = std::clamp(pred, clamp.lo, clamp.hi);
                int64_t const sample = full_dst[gi] + pred;
                int64_t const s_sh = sample >> dshift;
                if (static_cast<uint64_t>(s_sh) + 32768ULL > 65535ULL) [[unlikely]] {
                    if (exceeds_safety_limit(sample, kSampleSafetyLimit))
                        throw std::runtime_error("TAK-X dense LPC IIR overflow");
                    full_dst[gi] = sample;
                    finish_scalar_fallback(gi + 1);
                    return true;
                }
                full_dst[gi] = sample;
                hist[P + i] = static_cast<int16_t>(s_sh);
                ++gi;
            }
            rem -= tmp;
            if (rem > 0) {
                std::memmove(hist, hist + tmp, static_cast<size_t>(P) * sizeof(int16_t));
            }
        }
        return true;
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    bool lpc_inv_i32_avx2(int64_t *__restrict full_dst, int start_gi, int end_gi, const ExpandedLpc &lpc, int qbits,
                          int dshift, const RangeClamp &clamp) {
        int const P = lpc.order;
        if (P < 5 || P > 256) return false;
        const int32_t *cr = lpc.c_rev32.data();
        int const p_pad = (P + 7) & ~7;

        // Stack-resident 16 KiB ring buffer + Block-4 Lookahead AVX2 for 24/32-bit PCM.
        constexpr int kHistCap = 4096;
        alignas(32) int32_t hist[kHistCap]{};
        for (int j = 0; j < P; ++j) {
            int64_t const hv = full_dst[start_gi - P + j] >> dshift;
            if (hv < -2147483647LL || hv > 2147483647LL) return false;
            hist[j] = static_cast<int32_t>(hv);
        }

        alignas(32) int32_t fpad[256]{};
        std::memcpy(fpad, cr, static_cast<size_t>(P) * sizeof(int32_t));

        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        int64_t const f1 = static_cast<int64_t>(cr[P - 1]);
        int64_t const f2 = static_cast<int64_t>(cr[P - 2]);
        int64_t const f3 = static_cast<int64_t>(cr[P - 3]);
        int const y = kHistCap - p_pad - 16;
        int gi = start_gi;
        int rem = end_gi - start_gi;

        auto finish_scalar_fallback = [&](int from_gi) {
            for (int g = from_gi; g < end_gi; ++g) {
                Int128 sum(bias);
                const int64_t *xp = full_dst + (g - P);
                for (int m = 0; m < P; ++m) sum.add_mul(static_cast<int64_t>(cr[m]), xp[m] >> dshift);
                full_dst[g] = lpc_finish_sample_i128<HasClamp>(full_dst[g], sum, rshift, clamp);
            }
        };

        while (rem > 0) {
            int const tmp = std::min(y, rem);
            int i = 0;
            for (; i + 3 < tmp; i += 4) {
                _mm_storeu_si128(reinterpret_cast<__m128i *>(hist + i + P), _mm_setzero_si128());
                if (p_pad > P) {
                    _mm256_storeu_si256(reinterpret_cast<__m256i *>(hist + i + P + 4), _mm256_setzero_si256());
                }
                const int32_t *r0 = hist + i;
                __m256i a0 = _mm256_setzero_si256();
                __m256i a1 = _mm256_setzero_si256();
                __m256i a2 = _mm256_setzero_si256();
                __m256i a3 = _mm256_setzero_si256();
                for (int j = 0; j < p_pad; j += 8) {
                    __m256i const vc = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                    __m256i const vc_hi = _mm256_srli_epi64(vc, 32);
                    __m256i const x0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 0));
                    __m256i const x1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 1));
                    __m256i const x2 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 2));
                    __m256i const x3 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 3));
                    a0 = _mm256_add_epi64(a0, _mm256_add_epi64(_mm256_mul_epi32(x0, vc),
                                                               _mm256_mul_epi32(_mm256_srli_epi64(x0, 32), vc_hi)));
                    a1 = _mm256_add_epi64(a1, _mm256_add_epi64(_mm256_mul_epi32(x1, vc),
                                                               _mm256_mul_epi32(_mm256_srli_epi64(x1, 32), vc_hi)));
                    a2 = _mm256_add_epi64(a2, _mm256_add_epi64(_mm256_mul_epi32(x2, vc),
                                                               _mm256_mul_epi32(_mm256_srli_epi64(x2, 32), vc_hi)));
                    a3 = _mm256_add_epi64(a3, _mm256_add_epi64(_mm256_mul_epi32(x3, vc),
                                                               _mm256_mul_epi32(_mm256_srli_epi64(x3, 32), vc_hi)));
                }
                int64_t p0 = bias + hsum256_i64_avx2(a0);
                int64_t p1 = bias + hsum256_i64_avx2(a1);
                int64_t p2 = bias + hsum256_i64_avx2(a2);
                int64_t p3 = bias + hsum256_i64_avx2(a3);

                auto step_k = [&](int k, int64_t pk, int64_t &nr_out) -> bool {
                    int64_t pred = pk >> rshift;
                    if constexpr (HasClamp) pred = std::clamp(pred, clamp.lo, clamp.hi);
                    int64_t const sample = full_dst[gi + k] + pred;
                    if (exceeds_safety_limit(sample, kSampleSafetyLimit))
                        throw std::runtime_error("TAK-X dense LPC IIR overflow");
                    full_dst[gi + k] = sample;
                    int64_t const s_sh = sample >> dshift;
                    if (s_sh < -2147483647LL || s_sh > 2147483647LL) [[unlikely]] {
                        finish_scalar_fallback(gi + k + 1);
                        return false;
                    }
                    hist[i + P + k] = static_cast<int32_t>(s_sh);
                    nr_out = s_sh;
                    return true;
                };

                int64_t nr = 0;
                if (!step_k(0, p0, nr)) return true;
                p1 += nr * f1;
                p2 += nr * f2;
                p3 += nr * f3;
                if (!step_k(1, p1, nr)) return true;
                p2 += nr * f1;
                p3 += nr * f2;
                if (!step_k(2, p2, nr)) return true;
                p3 += nr * f1;
                if (!step_k(3, p3, nr)) return true;
                gi += 4;
            }
            for (; i < tmp; ++i) {
                int64_t s64 = bias;
                const int32_t *r0 = hist + i;
                for (int m = 0; m < P; ++m) s64 += static_cast<int64_t>(cr[m]) * static_cast<int64_t>(r0[m]);
                int64_t pred = s64 >> rshift;
                if constexpr (HasClamp) pred = std::clamp(pred, clamp.lo, clamp.hi);
                int64_t const sample = full_dst[gi] + pred;
                if (exceeds_safety_limit(sample, kSampleSafetyLimit))
                    throw std::runtime_error("TAK-X dense LPC IIR overflow");
                full_dst[gi] = sample;
                int64_t const s_sh = sample >> dshift;
                if (s_sh < -2147483647LL || s_sh > 2147483647LL) [[unlikely]] {
                    finish_scalar_fallback(gi + 1);
                    return true;
                }
                hist[P + i] = static_cast<int32_t>(s_sh);
                ++gi;
            }
            rem -= tmp;
            if (rem > 0) {
                std::memmove(hist, hist + tmp, static_cast<size_t>(P) * sizeof(int32_t));
            }
        }
        return true;
    }

    template bool lpc_inv_i16_avx2<true>(int64_t *__restrict, int, int, const ExpandedLpc &, int, int,
                                         const RangeClamp &);
    template bool lpc_inv_i16_avx2<false>(int64_t *__restrict, int, int, const ExpandedLpc &, int, int,
                                          const RangeClamp &);
    template bool lpc_inv_i32_avx2<true>(int64_t *__restrict, int, int, const ExpandedLpc &, int, int,
                                         const RangeClamp &);
    template bool lpc_inv_i32_avx2<false>(int64_t *__restrict, int, int, const ExpandedLpc &, int, int,
                                          const RangeClamp &);

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    bool lpc_fwd_i32_split15_avx2_core(const int16_t *__restrict hist_hi, const int16_t *__restrict hist_lo,
                                       const int32_t *__restrict hist_x32, const int64_t *__restrict raw_x, int count,
                                       const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp,
                                       int64_t *__restrict e_out, int32_t max_hi = 32768) noexcept {
        int const P = lpc.order;
        int const qbits = lpc.qbits;
        int const n_ovf = lpc.n_ovf;
        int const p_pad = (P + 15) & ~15;
        alignas(32) int16_t local_fpad[256];
        LpcLaneChunk local_lane_chunks[16];
        const int16_t *fpad = lpc.c_rev16.data();
        const LpcLaneChunk *lchunks = lpc.lane_chunks.data();
        int n_lchunks = lpc.n_lane_chunks;
        int64_t sum_abs_c16 = lpc.sum_abs_c16;
        int64_t max_pos_neg_c16 = lpc.max_pos_neg_c16;
        if (n_lchunks <= 0) {
            std::memcpy(local_fpad, lpc.c_rev16.data(), static_cast<size_t>(P) * sizeof(int16_t));
            std::memset(local_fpad + P, 0, static_cast<size_t>(p_pad - P) * sizeof(int16_t));
            n_lchunks = build_lpc_i16_lane_chunks(local_fpad, p_pad, local_lane_chunks);
            sum_abs_c16 = 0;
            int64_t sp = 0, sn = 0;
            for (int j = 0; j < P; ++j) {
                int64_t const c = static_cast<int64_t>(local_fpad[j]);
                sum_abs_c16 += (c < 0) ? -c : c;
                if (c > 0)
                    sp += c;
                else if (c < 0)
                    sn -= c;
            }
            max_pos_neg_c16 = std::max(sp, sn);
            fpad = local_fpad;
            lchunks = local_lane_chunks;
        }
        bool const hi_fits_i32 = (static_cast<int64_t>(max_hi) * sum_abs_c16 <= 2140000000LL);
        bool const lo_fits_i32 = (max_pos_neg_c16 <= 65535LL);
        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        int64_t const clo = clamp.lo, chi = clamp.hi;
        __m256i const vbias = _mm256_set1_epi64x(bias);
        __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
        __m256i const vsign_sh = _mm256_set1_epi64x((rshift > 0) ? (1LL << (63 - rshift)) : 0LL);
        __m256i const vclo = _mm256_set1_epi64x(clo);
        __m256i const vchi = _mm256_set1_epi64x(chi);
        __m256i const v_2p38 = _mm256_set1_epi64x(1LL << 38);
        __m256i const v_lim_xor = _mm256_set1_epi64x(static_cast<int64_t>((2ULL << 38) ^ 0x8000000000000000ULL));
        __m256i vovf = _mm256_setzero_si256();
        bool ovf = false;

        int i = 0;
        for (; i + 7 < count; i += 8) {
            const int16_t *rh0 = hist_hi + i;
            const int16_t *rl0 = hist_lo + i;
            __m256i vh03, vh47, vl03, vl47;
            if (hi_fits_i32) {
                __m256i a0 = _mm256_setzero_si256();
                __m256i a1 = _mm256_setzero_si256();
                __m256i a2 = _mm256_setzero_si256();
                __m256i a3 = _mm256_setzero_si256();
                __m256i a4 = _mm256_setzero_si256();
                __m256i a5 = _mm256_setzero_si256();
                __m256i a6 = _mm256_setzero_si256();
                __m256i a7 = _mm256_setzero_si256();
                for (int j = 0; j < p_pad; j += 16) {
                    __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                    const int16_t *rj = rh0 + j;
                    a0 = _mm256_add_epi32(
                        a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf));
                    a1 = _mm256_add_epi32(
                        a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf));
                    a2 = _mm256_add_epi32(
                        a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf));
                    a3 = _mm256_add_epi32(
                        a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf));
                    a4 = _mm256_add_epi32(
                        a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vf));
                    a5 = _mm256_add_epi32(
                        a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vf));
                    a6 = _mm256_add_epi32(
                        a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vf));
                    a7 = _mm256_add_epi32(
                        a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vf));
                }
                vh03 = hadd4_i32_to_i64_avx2(a0, a1, a2, a3);
                vh47 = hadd4_i32_to_i64_avx2(a4, a5, a6, a7);
            } else {
                __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                __m256i u45 = _mm256_setzero_si256(), u67 = _mm256_setzero_si256();
                for (int c = 0; c < n_lchunks; ++c) {
                    __m256i a0 = _mm256_setzero_si256();
                    __m256i a1 = _mm256_setzero_si256();
                    __m256i a2 = _mm256_setzero_si256();
                    __m256i a3 = _mm256_setzero_si256();
                    __m256i a4 = _mm256_setzero_si256();
                    __m256i a5 = _mm256_setzero_si256();
                    __m256i a6 = _mm256_setzero_si256();
                    __m256i a7 = _mm256_setzero_si256();
                    for (int j = lchunks[c].j0; j < lchunks[c].j1; j += 16) {
                        __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                        const int16_t *rj = rh0 + j;
                        a0 = _mm256_add_epi32(
                            a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf));
                        a1 = _mm256_add_epi32(
                            a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf));
                        a2 = _mm256_add_epi32(
                            a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf));
                        a3 = _mm256_add_epi32(
                            a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf));
                        a4 = _mm256_add_epi32(
                            a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vf));
                        a5 = _mm256_add_epi32(
                            a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vf));
                        a6 = _mm256_add_epi32(
                            a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vf));
                        a7 = _mm256_add_epi32(
                            a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vf));
                    }
                    madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
                    madd_accum4_i64_avx2(a4, a5, a6, a7, u45, u67);
                }
                vh03 = madd_extract4_vec_i64_avx2(u01, u23);
                vh47 = madd_extract4_vec_i64_avx2(u45, u67);
            }
            if (lo_fits_i32) {
                __m256i a0 = _mm256_setzero_si256();
                __m256i a1 = _mm256_setzero_si256();
                __m256i a2 = _mm256_setzero_si256();
                __m256i a3 = _mm256_setzero_si256();
                __m256i a4 = _mm256_setzero_si256();
                __m256i a5 = _mm256_setzero_si256();
                __m256i a6 = _mm256_setzero_si256();
                __m256i a7 = _mm256_setzero_si256();
                for (int j = 0; j < p_pad; j += 16) {
                    __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                    const int16_t *rj = rl0 + j;
                    a0 = _mm256_add_epi32(
                        a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf));
                    a1 = _mm256_add_epi32(
                        a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf));
                    a2 = _mm256_add_epi32(
                        a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf));
                    a3 = _mm256_add_epi32(
                        a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf));
                    a4 = _mm256_add_epi32(
                        a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vf));
                    a5 = _mm256_add_epi32(
                        a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vf));
                    a6 = _mm256_add_epi32(
                        a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vf));
                    a7 = _mm256_add_epi32(
                        a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vf));
                }
                vl03 = hadd4_i32_to_i64_avx2(a0, a1, a2, a3);
                vl47 = hadd4_i32_to_i64_avx2(a4, a5, a6, a7);
            } else {
                __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                __m256i u45 = _mm256_setzero_si256(), u67 = _mm256_setzero_si256();
                for (int c = 0; c < n_lchunks; ++c) {
                    __m256i a0 = _mm256_setzero_si256();
                    __m256i a1 = _mm256_setzero_si256();
                    __m256i a2 = _mm256_setzero_si256();
                    __m256i a3 = _mm256_setzero_si256();
                    __m256i a4 = _mm256_setzero_si256();
                    __m256i a5 = _mm256_setzero_si256();
                    __m256i a6 = _mm256_setzero_si256();
                    __m256i a7 = _mm256_setzero_si256();
                    for (int j = lchunks[c].j0; j < lchunks[c].j1; j += 16) {
                        __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                        const int16_t *rj = rl0 + j;
                        a0 = _mm256_add_epi32(
                            a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf));
                        a1 = _mm256_add_epi32(
                            a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf));
                        a2 = _mm256_add_epi32(
                            a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf));
                        a3 = _mm256_add_epi32(
                            a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf));
                        a4 = _mm256_add_epi32(
                            a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vf));
                        a5 = _mm256_add_epi32(
                            a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vf));
                        a6 = _mm256_add_epi32(
                            a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vf));
                        a7 = _mm256_add_epi32(
                            a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vf));
                    }
                    madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
                    madd_accum4_i64_avx2(a4, a5, a6, a7, u45, u67);
                }
                vl03 = madd_extract4_vec_i64_avx2(u01, u23);
                vl47 = madd_extract4_vec_i64_avx2(u45, u67);
            }
            __m256i p03 = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vh03, 15)), vl03);
            __m256i p47 = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vh47, 15)), vl47);
            if (n_ovf > 0) {
                const int32_t *rx0 = hist_x32 + i;
                for (int u = 0; u < n_ovf; ++u) {
                    int const oi = lpc.ovf_idx[static_cast<size_t>(u)];
                    __m256i const vrem = _mm256_set1_epi64x(static_cast<int64_t>(lpc.ovf_rem[static_cast<size_t>(u)]));
                    __m256i const x03 =
                        _mm256_cvtepi32_epi64(_mm_loadu_si128(reinterpret_cast<const __m128i *>(rx0 + oi)));
                    __m256i const x47 =
                        _mm256_cvtepi32_epi64(_mm_loadu_si128(reinterpret_cast<const __m128i *>(rx0 + oi + 4)));
                    p03 = _mm256_add_epi64(p03, _mm256_mul_epi32(vrem, x03));
                    p47 = _mm256_add_epi64(p47, _mm256_mul_epi32(vrem, x47));
                }
            }
            emit_res4_avx2<HasClamp>(p03, raw_x + i, e_out + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                     vovf);
            emit_res4_avx2<HasClamp>(p47, raw_x + i + 4, e_out + i + 4, rshift, vsign, vsign_sh, vclo, vchi, v_2p38,
                                     v_lim_xor, vovf);
        }
        for (; i + 3 < count; i += 4) {
            const int16_t *rh0 = hist_hi + i;
            const int16_t *rl0 = hist_lo + i;
            __m256i uh01 = _mm256_setzero_si256(), uh23 = _mm256_setzero_si256();
            __m256i ul01 = _mm256_setzero_si256(), ul23 = _mm256_setzero_si256();
            if (n_lchunks == 1) {
                __m256i ah0 = _mm256_setzero_si256();
                __m256i ah1 = _mm256_setzero_si256();
                __m256i ah2 = _mm256_setzero_si256();
                __m256i ah3 = _mm256_setzero_si256();
                __m256i al0 = _mm256_setzero_si256();
                __m256i al1 = _mm256_setzero_si256();
                __m256i al2 = _mm256_setzero_si256();
                __m256i al3 = _mm256_setzero_si256();
                for (int j = 0; j < p_pad; j += 16) {
                    __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                    const int16_t *rhj = rh0 + j;
                    const int16_t *rlj = rl0 + j;
                    ah0 = _mm256_add_epi32(
                        ah0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rhj + 0)), vf));
                    ah1 = _mm256_add_epi32(
                        ah1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rhj + 1)), vf));
                    ah2 = _mm256_add_epi32(
                        ah2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rhj + 2)), vf));
                    ah3 = _mm256_add_epi32(
                        ah3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rhj + 3)), vf));
                    al0 = _mm256_add_epi32(
                        al0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rlj + 0)), vf));
                    al1 = _mm256_add_epi32(
                        al1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rlj + 1)), vf));
                    al2 = _mm256_add_epi32(
                        al2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rlj + 2)), vf));
                    al3 = _mm256_add_epi32(
                        al3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rlj + 3)), vf));
                }
                madd_accum4_i64_avx2(ah0, ah1, ah2, ah3, uh01, uh23);
                madd_accum4_i64_avx2(al0, al1, al2, al3, ul01, ul23);
            } else {
                for (int c = 0; c < n_lchunks; ++c) {
                    __m256i ah0 = _mm256_setzero_si256();
                    __m256i ah1 = _mm256_setzero_si256();
                    __m256i ah2 = _mm256_setzero_si256();
                    __m256i ah3 = _mm256_setzero_si256();
                    __m256i al0 = _mm256_setzero_si256();
                    __m256i al1 = _mm256_setzero_si256();
                    __m256i al2 = _mm256_setzero_si256();
                    __m256i al3 = _mm256_setzero_si256();
                    for (int j = lchunks[c].j0; j < lchunks[c].j1; j += 16) {
                        __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                        const int16_t *rhj = rh0 + j;
                        const int16_t *rlj = rl0 + j;
                        ah0 = _mm256_add_epi32(
                            ah0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rhj + 0)), vf));
                        ah1 = _mm256_add_epi32(
                            ah1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rhj + 1)), vf));
                        ah2 = _mm256_add_epi32(
                            ah2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rhj + 2)), vf));
                        ah3 = _mm256_add_epi32(
                            ah3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rhj + 3)), vf));
                        al0 = _mm256_add_epi32(
                            al0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rlj + 0)), vf));
                        al1 = _mm256_add_epi32(
                            al1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rlj + 1)), vf));
                        al2 = _mm256_add_epi32(
                            al2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rlj + 2)), vf));
                        al3 = _mm256_add_epi32(
                            al3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rlj + 3)), vf));
                    }
                    madd_accum4_i64_avx2(ah0, ah1, ah2, ah3, uh01, uh23);
                    madd_accum4_i64_avx2(al0, al1, al2, al3, ul01, ul23);
                }
            }
            __m256i const vh03 = madd_extract4_vec_i64_avx2(uh01, uh23);
            __m256i const vl03 = madd_extract4_vec_i64_avx2(ul01, ul23);
            __m256i p03 = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vh03, 15)), vl03);
            if (n_ovf > 0) {
                const int32_t *rx0 = hist_x32 + i;
                for (int u = 0; u < n_ovf; ++u) {
                    int const oi = lpc.ovf_idx[static_cast<size_t>(u)];
                    __m256i const vrem = _mm256_set1_epi64x(static_cast<int64_t>(lpc.ovf_rem[static_cast<size_t>(u)]));
                    __m256i const x03 =
                        _mm256_cvtepi32_epi64(_mm_loadu_si128(reinterpret_cast<const __m128i *>(rx0 + oi)));
                    p03 = _mm256_add_epi64(p03, _mm256_mul_epi32(vrem, x03));
                }
            }
            emit_res4_avx2<HasClamp>(p03, raw_x + i, e_out + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                     vovf);
        }
        if (!_mm256_testz_si256(vovf, vovf)) ovf = true;
        const int32_t *cr32 = lpc.c_rev32.data();
        for (; i < count; ++i) {
            const int32_t *r0 = hist_x32 + i;
            int64_t v = bias;
            for (int j = 0; j < P; ++j) v += static_cast<int64_t>(cr32[j]) * static_cast<int64_t>(r0[j]);
            int64_t pred = v >> rshift;
            if constexpr (HasClamp) pred = std::clamp(pred, clo, chi);
            int64_t const r = raw_x[i] - pred;
            if (residual_exceeds_38(r)) ovf = true;
            e_out[i] = r;
        }
        return !ovf;
    }

    inline bool lpc_fwd_i32_split15_avx2(const int16_t *__restrict hist_hi, const int16_t *__restrict hist_lo,
                                         const int32_t *__restrict hist_x32, const int64_t *__restrict raw_x, int count,
                                         const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp,
                                         int64_t *__restrict e_out, int32_t max_hi = 32768) noexcept {
        return clamp.active ? lpc_fwd_i32_split15_avx2_core<true>(hist_hi, hist_lo, hist_x32, raw_x, count, lpc, dshift,
                                                                  clamp, e_out, max_hi)
                            : lpc_fwd_i32_split15_avx2_core<false>(hist_hi, hist_lo, hist_x32, raw_x, count, lpc,
                                                                   dshift, clamp, e_out, max_hi);
    }

    TAKX_LPC_AVX2_INLINE void lpc_dot8_i16_avx2(const int16_t *__restrict r0, const int16_t *__restrict fpad, int p_pad,
                                                const LpcLaneChunk *__restrict lchunks, int n_lchunks,
                                                bool sum_fits_i32, bool lane_fits_i32, __m256i &out03,
                                                __m256i &out47) noexcept {
        if (sum_fits_i32 || lane_fits_i32 || n_lchunks == 1) {
            __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
            __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
            __m256i a4 = _mm256_setzero_si256(), a5 = _mm256_setzero_si256();
            __m256i a6 = _mm256_setzero_si256(), a7 = _mm256_setzero_si256();
            for (int j = 0; j < p_pad; j += 16) {
                __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                const int16_t *rj = r0 + j;
                a0 = _mm256_add_epi32(
                    a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf));
                a1 = _mm256_add_epi32(
                    a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf));
                a2 = _mm256_add_epi32(
                    a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf));
                a3 = _mm256_add_epi32(
                    a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf));
                a4 = _mm256_add_epi32(
                    a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vf));
                a5 = _mm256_add_epi32(
                    a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vf));
                a6 = _mm256_add_epi32(
                    a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vf));
                a7 = _mm256_add_epi32(
                    a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vf));
            }
            if (sum_fits_i32) {
                out03 = hadd4_i32_to_i64_avx2(a0, a1, a2, a3);
                out47 = hadd4_i32_to_i64_avx2(a4, a5, a6, a7);
            } else {
                __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                __m256i u45 = _mm256_setzero_si256(), u67 = _mm256_setzero_si256();
                madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
                madd_accum4_i64_avx2(a4, a5, a6, a7, u45, u67);
                out03 = madd_extract4_vec_i64_avx2(u01, u23);
                out47 = madd_extract4_vec_i64_avx2(u45, u67);
            }
            return;
        }
        __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
        __m256i u45 = _mm256_setzero_si256(), u67 = _mm256_setzero_si256();
        for (int c = 0; c < n_lchunks; ++c) {
            __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
            __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
            __m256i a4 = _mm256_setzero_si256(), a5 = _mm256_setzero_si256();
            __m256i a6 = _mm256_setzero_si256(), a7 = _mm256_setzero_si256();
            for (int j = lchunks[c].j0; j < lchunks[c].j1; j += 16) {
                __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                const int16_t *rj = r0 + j;
                a0 = _mm256_add_epi32(
                    a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf));
                a1 = _mm256_add_epi32(
                    a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf));
                a2 = _mm256_add_epi32(
                    a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf));
                a3 = _mm256_add_epi32(
                    a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf));
                a4 = _mm256_add_epi32(
                    a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vf));
                a5 = _mm256_add_epi32(
                    a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vf));
                a6 = _mm256_add_epi32(
                    a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vf));
                a7 = _mm256_add_epi32(
                    a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vf));
            }
            madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
            madd_accum4_i64_avx2(a4, a5, a6, a7, u45, u67);
        }
        out03 = madd_extract4_vec_i64_avx2(u01, u23);
        out47 = madd_extract4_vec_i64_avx2(u45, u67);
    }

    TAKX_LPC_AVX2_INLINE __m256i lpc_dot4_i16_avx2(const int16_t *__restrict r0, const int16_t *__restrict fpad,
                                                   int p_pad, const LpcLaneChunk *__restrict lchunks, int n_lchunks,
                                                   bool sum_fits_i32, bool lane_fits_i32) noexcept {
        if (sum_fits_i32 || lane_fits_i32 || n_lchunks == 1) {
            __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
            __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
            for (int j = 0; j < p_pad; j += 16) {
                __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                const int16_t *rj = r0 + j;
                a0 = _mm256_add_epi32(
                    a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf));
                a1 = _mm256_add_epi32(
                    a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf));
                a2 = _mm256_add_epi32(
                    a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf));
                a3 = _mm256_add_epi32(
                    a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf));
            }
            if (sum_fits_i32) return hadd4_i32_to_i64_avx2(a0, a1, a2, a3);
            __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
            madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
            return madd_extract4_vec_i64_avx2(u01, u23);
        }
        __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
        for (int c = 0; c < n_lchunks; ++c) {
            __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
            __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
            for (int j = lchunks[c].j0; j < lchunks[c].j1; j += 16) {
                __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                const int16_t *rj = r0 + j;
                a0 = _mm256_add_epi32(
                    a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf));
                a1 = _mm256_add_epi32(
                    a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf));
                a2 = _mm256_add_epi32(
                    a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf));
                a3 = _mm256_add_epi32(
                    a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf));
            }
            madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
        }
        return madd_extract4_vec_i64_avx2(u01, u23);
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    bool lpc_fwd_split12_avx2_core(const int16_t *__restrict hist_hi, const int16_t *__restrict hist_lo,
                                   const int32_t *__restrict hist_x32, const int64_t *__restrict raw_x, int count,
                                   const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp,
                                   int64_t *__restrict e_out, int32_t max_hi) noexcept {
        int const P = lpc.order;
        int const qbits = lpc.qbits;
        int const p_pad = (P + 15) & ~15;
        uint16_t const hi_mask = lpc.c_hi_blk_mask;
        const int16_t *fpad = lpc.c_lo16.data();
        const int16_t *chipad = lpc.c_hi16.data();
        const LpcLaneChunk *lchunks = lpc.clo_lane_chunks.data();
        int n_lchunks = lpc.n_clo_lane_chunks;
        int64_t sum_abs_clo = lpc.sum_abs_clo16;
        LpcLaneChunk local_chunks[16];
        if (n_lchunks <= 0) {
            n_lchunks = build_lpc_i16_lane_chunks(fpad, p_pad, local_chunks);
            lchunks = local_chunks;
            sum_abs_clo = 0;
            for (int j = 0; j < P; ++j) sum_abs_clo += std::abs(static_cast<int64_t>(fpad[j]));
        }
        bool const hi_fits_i32 = (static_cast<int64_t>(max_hi) * sum_abs_clo <= 2140000000LL);
        bool const hi_lane_fits =
            hi_fits_i32 || (static_cast<int64_t>(max_hi) * lpc.max_lane_sum_clo16 <= 2140000000LL);
        bool const lo_fits_i32 = (2048LL * sum_abs_clo <= 2140000000LL);
        bool const lo_lane_fits = lo_fits_i32 || (2048LL * lpc.max_lane_sum_clo16 <= 2140000000LL);
        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        int64_t const clo = clamp.lo, chi = clamp.hi;
        __m256i const vbias = _mm256_set1_epi64x(bias);
        __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
        __m256i const vsign_sh = _mm256_set1_epi64x((rshift > 0) ? (1LL << (63 - rshift)) : 0LL);
        __m256i const vclo = _mm256_set1_epi64x(clo);
        __m256i const vchi = _mm256_set1_epi64x(chi);
        __m256i const v_2p38 = _mm256_set1_epi64x(1LL << 38);
        __m256i const v_lim_xor = _mm256_set1_epi64x(static_cast<int64_t>((2ULL << 38) ^ 0x8000000000000000ULL));
        __m256i vovf = _mm256_setzero_si256();
        bool ovf = false;

        bool const hh_sum_fit = (static_cast<int64_t>(max_hi) * lpc.sum_abs_chi16 <= 2140000000LL);
        bool const hh_lane_fit = hh_sum_fit || (static_cast<int64_t>(max_hi) * lpc.max_lane_sum_chi16 <= 2140000000LL);
        bool const hl_sum_fit = (2048LL * lpc.sum_abs_chi16 <= 2140000000LL);
        bool const hl_lane_fit = hl_sum_fit || (2048LL * lpc.max_lane_sum_chi16 <= 2140000000LL);
        int i = 0;
        for (; i + 7 < count; i += 8) {
            const int16_t *rh0 = hist_hi + i;
            const int16_t *rl0 = hist_lo + i;
            __m256i vh03, vh47, vl03, vl47;
            lpc_dot8_i16_avx2(rh0, fpad, p_pad, lchunks, n_lchunks, hi_fits_i32, hi_lane_fits, vh03, vh47);
            lpc_dot8_i16_avx2(rl0, fpad, p_pad, lchunks, n_lchunks, lo_fits_i32, lo_lane_fits, vl03, vl47);
            __m256i p03 = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vh03, 12)), vl03);
            __m256i p47 = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vh47, 12)), vl47);
            if (hi_mask != 0u) {
                __m256i hh03, hh47, hl03, hl47;
                lpc_hi_blk_dot8_i16_avx2(rh0, chipad, hi_mask, hh_sum_fit, hh_lane_fit, hh03, hh47);
                p03 = _mm256_add_epi64(p03, _mm256_slli_epi64(hh03, 27));
                p47 = _mm256_add_epi64(p47, _mm256_slli_epi64(hh47, 27));
                lpc_hi_blk_dot8_i16_avx2(rl0, chipad, hi_mask, hl_sum_fit, hl_lane_fit, hl03, hl47);
                p03 = _mm256_add_epi64(p03, _mm256_slli_epi64(hl03, 15));
                p47 = _mm256_add_epi64(p47, _mm256_slli_epi64(hl47, 15));
            }
            emit_res4_avx2<HasClamp>(p03, raw_x + i, e_out + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                     vovf);
            emit_res4_avx2<HasClamp>(p47, raw_x + i + 4, e_out + i + 4, rshift, vsign, vsign_sh, vclo, vchi, v_2p38,
                                     v_lim_xor, vovf);
        }
        for (; i + 3 < count; i += 4) {
            const int16_t *rh0 = hist_hi + i;
            const int16_t *rl0 = hist_lo + i;
            __m256i const vh03 = lpc_dot4_i16_avx2(rh0, fpad, p_pad, lchunks, n_lchunks, hi_fits_i32, hi_lane_fits);
            __m256i const vl03 = lpc_dot4_i16_avx2(rl0, fpad, p_pad, lchunks, n_lchunks, lo_fits_i32, lo_lane_fits);
            __m256i p03 = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vh03, 12)), vl03);
            if (hi_mask != 0u) {
                __m256i const hh03 = lpc_hi_blk_dot4_i16_avx2(rh0, chipad, hi_mask, hh_sum_fit, hh_lane_fit);
                p03 = _mm256_add_epi64(p03, _mm256_slli_epi64(hh03, 27));
                __m256i const hl03 = lpc_hi_blk_dot4_i16_avx2(rl0, chipad, hi_mask, hl_sum_fit, hl_lane_fit);
                p03 = _mm256_add_epi64(p03, _mm256_slli_epi64(hl03, 15));
            }
            emit_res4_avx2<HasClamp>(p03, raw_x + i, e_out + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                     vovf);
        }
        if (!_mm256_testz_si256(vovf, vovf)) ovf = true;
        const int32_t *cr32 = lpc.c_rev32.data();
        for (; i < count; ++i) {
            const int32_t *r0 = hist_x32 + i;
            int64_t v = bias;
            for (int j = 0; j < P; ++j) v += static_cast<int64_t>(cr32[j]) * static_cast<int64_t>(r0[j]);
            int64_t pred = v >> rshift;
            if constexpr (HasClamp) pred = std::clamp(pred, clo, chi);
            int64_t const r = raw_x[i] - pred;
            if (residual_exceeds_38(r)) ovf = true;
            e_out[i] = r;
        }
        return !ovf;
    }

    inline bool lpc_fwd_split12_avx2(const int16_t *__restrict hist_hi, const int16_t *__restrict hist_lo,
                                     const int32_t *__restrict hist_x32, const int64_t *__restrict raw_x, int count,
                                     const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp,
                                     int64_t *__restrict e_out, int32_t max_hi) noexcept {
        return clamp.active ? lpc_fwd_split12_avx2_core<true>(hist_hi, hist_lo, hist_x32, raw_x, count, lpc, dshift,
                                                              clamp, e_out, max_hi)
                            : lpc_fwd_split12_avx2_core<false>(hist_hi, hist_lo, hist_x32, raw_x, count, lpc, dshift,
                                                               clamp, e_out, max_hi);
    }

    template <bool HasClamp>
    TAKX_LPC_AVX2_INLINE void emit_pair8_accum_avx2(__m256i ae, __m256i ao, const int64_t *__restrict raw_p, int rshift,
                                                    __m256i vsign, __m256i vsign_sh, __m256i vclo, __m256i vchi,
                                                    __m256i v_2p38, __m256i v_lim_xor, __m256i &vovf, __m256i &vor,
                                                    __m256i &vsum) noexcept {
        __m256i const t0 = _mm256_unpacklo_epi64(ae, ao);
        __m256i const t1 = _mm256_unpackhi_epi64(ae, ao);
        __m256i const p03 = _mm256_permute2x128_si256(t0, t1, 0x20);
        __m256i const p47 = _mm256_permute2x128_si256(t0, t1, 0x31);
        emit_res4_accum_avx2<HasClamp>(p03, raw_p, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor, vovf, vor,
                                       vsum);
        emit_res4_accum_avx2<HasClamp>(p47, raw_p + 4, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor, vovf,
                                       vor, vsum);
    }

    template <bool HasClamp>
    TAKX_LPC_AVX2_INLINE void emit_pair8_avx2(int idx, __m256i ae, __m256i ao, const int64_t *__restrict raw_x,
                                              int64_t *__restrict e_out, int rshift, __m256i vsign, __m256i vsign_sh,
                                              __m256i vclo, __m256i vchi, __m256i v_2p38, __m256i v_lim_xor,
                                              __m256i &vovf) noexcept {
        __m256i const t0 = _mm256_unpacklo_epi64(ae, ao);
        __m256i const t1 = _mm256_unpackhi_epi64(ae, ao);
        __m256i const p03 = _mm256_permute2x128_si256(t0, t1, 0x20);
        __m256i const p47 = _mm256_permute2x128_si256(t0, t1, 0x31);
        emit_res4_avx2<HasClamp>(p03, raw_x + idx, e_out + idx, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                 vovf);
        emit_res4_avx2<HasClamp>(p47, raw_x + idx + 4, e_out + idx + 4, rshift, vsign, vsign_sh, vclo, vchi, v_2p38,
                                 v_lim_xor, vovf);
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    bool lpc_fwd_i32_avx2_core(const int32_t *__restrict hist_x32, const int64_t *__restrict raw_x, int count,
                               const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp,
                               int64_t *__restrict e_out) noexcept {
        int const P = lpc.order;
        const int32_t *__restrict cr = lpc.c_rev32.data();
        int const rshift = lpc.qbits - dshift;
        int64_t const bias = lpc_round_bias(lpc.qbits, dshift);
        int64_t const clo = clamp.lo, chi = clamp.hi;
        __m256i const vbias = _mm256_set1_epi64x(bias);
        __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
        __m256i const vsign_sh = _mm256_set1_epi64x((rshift > 0) ? (1LL << (63 - rshift)) : 0LL);
        __m256i const vclo = _mm256_set1_epi64x(clo);
        __m256i const vchi = _mm256_set1_epi64x(chi);
        __m256i const v_2p38 = _mm256_set1_epi64x(1LL << 38);
        __m256i const v_lim_xor = _mm256_set1_epi64x(static_cast<int64_t>((2ULL << 38) ^ 0x8000000000000000ULL));
        __m256i vovf = _mm256_setzero_si256();
        bool ovf = false;

        int i = 0;
        for (; i + 15 < count; i += 16) {
            const int32_t *__restrict r0 = hist_x32 + i;
            __m256i ae0 = vbias, ao0 = vbias;
            __m256i ae1 = vbias, ao1 = vbias;
            if (P > 0) {
                __m256i w0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 0));
                __m256i w1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 8));
                int j = 0;
                for (; j + 1 < P; j += 2) {
                    __m256i const vc0 = _mm256_set1_epi32(cr[j]);
                    __m256i const vc1 = _mm256_set1_epi32(cr[j + 1]);
                    __m256i const o0 = _mm256_srli_epi64(w0, 32);
                    __m256i const o1 = _mm256_srli_epi64(w1, 32);
                    const int32_t *rjn = r0 + j + 2;
                    __m256i const wn0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rjn + 0));
                    __m256i const wn1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rjn + 8));
                    ae0 = _mm256_add_epi64(ae0, _mm256_add_epi64(_mm256_mul_epi32(w0, vc0), _mm256_mul_epi32(o0, vc1)));
                    ao0 =
                        _mm256_add_epi64(ao0, _mm256_add_epi64(_mm256_mul_epi32(o0, vc0), _mm256_mul_epi32(wn0, vc1)));
                    ae1 = _mm256_add_epi64(ae1, _mm256_add_epi64(_mm256_mul_epi32(w1, vc0), _mm256_mul_epi32(o1, vc1)));
                    ao1 =
                        _mm256_add_epi64(ao1, _mm256_add_epi64(_mm256_mul_epi32(o1, vc0), _mm256_mul_epi32(wn1, vc1)));
                    w0 = wn0;
                    w1 = wn1;
                }
                if (j < P) {
                    __m256i const vc = _mm256_set1_epi32(cr[j]);
                    ae0 = _mm256_add_epi64(ae0, _mm256_mul_epi32(w0, vc));
                    ao0 = _mm256_add_epi64(ao0, _mm256_mul_epi32(_mm256_srli_epi64(w0, 32), vc));
                    ae1 = _mm256_add_epi64(ae1, _mm256_mul_epi32(w1, vc));
                    ao1 = _mm256_add_epi64(ao1, _mm256_mul_epi32(_mm256_srli_epi64(w1, 32), vc));
                }
            }
            emit_pair8_avx2<HasClamp>(i + 0, ae0, ao0, raw_x, e_out, rshift, vsign, vsign_sh, vclo, vchi, v_2p38,
                                      v_lim_xor, vovf);
            emit_pair8_avx2<HasClamp>(i + 8, ae1, ao1, raw_x, e_out, rshift, vsign, vsign_sh, vclo, vchi, v_2p38,
                                      v_lim_xor, vovf);
        }
        for (; i + 3 < count; i += 4) {
            const int32_t *__restrict r0 = hist_x32 + i;
            __m256i a0 = vbias;
            for (int j = 0; j < P; ++j) {
                __m256i const vc = _mm256_set1_epi32(cr[j]);
                __m256i const x0 = _mm256_cvtepi32_epi64(_mm_loadu_si128(reinterpret_cast<const __m128i *>(r0 + j)));
                a0 = _mm256_add_epi64(a0, _mm256_mul_epi32(x0, vc));
            }
            emit_res4_avx2<HasClamp>(a0, raw_x + i, e_out + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                     vovf);
        }
        if (!_mm256_testz_si256(vovf, vovf)) ovf = true;
        for (; i < count; ++i) {
            int64_t sum = bias;
            const int32_t *r0 = hist_x32 + i;
            for (int j = 0; j < P; ++j) sum += static_cast<int64_t>(cr[j]) * static_cast<int64_t>(r0[j]);
            int64_t pred = sum >> rshift;
            if constexpr (HasClamp) pred = std::clamp(pred, clo, chi);
            int64_t const r = raw_x[i] - pred;
            if (residual_exceeds_38(r)) ovf = true;
            e_out[i] = r;
        }
        return !ovf;
    }

    inline bool lpc_fwd_i32_avx2(const int32_t *__restrict hist_x32, const int64_t *__restrict raw_x, int count,
                                 const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp,
                                 int64_t *__restrict e_out) noexcept {
        return clamp.active ? lpc_fwd_i32_avx2_core<true>(hist_x32, raw_x, count, lpc, dshift, clamp, e_out)
                            : lpc_fwd_i32_avx2_core<false>(hist_x32, raw_x, count, lpc, dshift, clamp, e_out);
    }

#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    double irls_eval_err_avx2(const double *__restrict x_base, const double *__restrict y_base, double y_scale,
                              int n_rows, int step, int P, const double *__restrict a_rev, double *__restrict err_out,
                              int &cnt_out) noexcept {
        double sum_abs = 0.0;
        int cnt = 0;
        int t = 0;
        int const step3 = step * 3;
        int const step4 = step * 4;
        if (step == 1) {
            for (; t + 7 < n_rows; t += 8) {
                const double *__restrict x0 = x_base + t;
                __m256d acc0 = _mm256_setzero_pd();
                __m256d acc1 = _mm256_setzero_pd();
                for (int u = 0; u < P; ++u) {
                    __m256d const va = _mm256_set1_pd(a_rev[u]);
                    acc0 = _mm256_add_pd(acc0, _mm256_mul_pd(va, _mm256_loadu_pd(x0 + u)));
                    acc1 = _mm256_add_pd(acc1, _mm256_mul_pd(va, _mm256_loadu_pd(x0 + u + 4)));
                }
                alignas(32) double p[8];
                _mm256_store_pd(p, acc0);
                _mm256_store_pd(p + 4, acc1);
                for (int k = 0; k < 8; ++k) {
                    double const ae = std::abs(y_scale * y_base[t + k] - p[k]);
                    err_out[t + k] = ae;
                    sum_abs += ae;
                }
                cnt += 8;
            }
            for (; t + 3 < n_rows; t += 4) {
                const double *__restrict x0 = x_base + t;
                __m256d acc = _mm256_setzero_pd();
                for (int u = 0; u < P; ++u) {
                    __m256d const va = _mm256_set1_pd(a_rev[u]);
                    acc = _mm256_add_pd(acc, _mm256_mul_pd(va, _mm256_loadu_pd(x0 + u)));
                }
                alignas(32) double p[4];
                _mm256_store_pd(p, acc);
                for (int k = 0; k < 4; ++k) {
                    double const ae = std::abs(y_scale * y_base[t + k] - p[k]);
                    err_out[t + k] = ae;
                    sum_abs += ae;
                }
                cnt += 4;
            }
        } else if (step == 2) {
            for (; t + 7 < n_rows; t += 8) {
                const double *__restrict x0 = x_base + t;
                __m256d acc = _mm256_setzero_pd();
                for (int u = 0; u < P; ++u) {
                    __m256d const va = _mm256_set1_pd(a_rev[u]);
                    __m256d const v0 = _mm256_loadu_pd(x0 + u);
                    __m256d const v1 = _mm256_loadu_pd(x0 + u + 4);
                    __m256d const vx = _mm256_permute4x64_pd(_mm256_unpacklo_pd(v0, v1), 0xD8);
                    acc = _mm256_add_pd(acc, _mm256_mul_pd(va, vx));
                }
                alignas(32) double p[4];
                _mm256_store_pd(p, acc);
                for (int k = 0; k < 4; ++k) {
                    int const tk = t + k * 2;
                    double const ae = std::abs(y_scale * y_base[tk] - p[k]);
                    err_out[tk] = ae;
                    sum_abs += ae;
                }
                cnt += 4;
            }
        } else {
            int const step2 = step * 2;
            for (; t + step3 < n_rows; t += step4) {
                const double *__restrict x0 = x_base + t;
                const double *__restrict x1 = x0 + step;
                const double *__restrict x2 = x0 + step2;
                const double *__restrict x3 = x0 + step3;
                __m256d acc = _mm256_setzero_pd();
                for (int u = 0; u < P; ++u) {
                    __m256d const va = _mm256_set1_pd(a_rev[u]);
                    __m256d const vx = _mm256_set_pd(x3[u], x2[u], x1[u], x0[u]);
                    acc = _mm256_add_pd(acc, _mm256_mul_pd(va, vx));
                }
                alignas(32) double p[4];
                _mm256_store_pd(p, acc);
                for (int k = 0; k < 4; ++k) {
                    int const tk = t + k * step;
                    double const ae = std::abs(y_scale * y_base[tk] - p[k]);
                    err_out[tk] = ae;
                    sum_abs += ae;
                }
                cnt += 4;
            }
        }
        for (; t < n_rows; t += step) {
            const double *xv = x_base + t;
            double pred = 0.0;
            for (int u = 0; u < P; ++u) pred += a_rev[u] * xv[u];
            double const ae = std::abs(y_scale * y_base[t] - pred);
            err_out[t] = ae;
            sum_abs += ae;
            ++cnt;
        }
        cnt_out = cnt;
        return sum_abs;
    }

    template <int FixedStep>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    void irls_accum_gram_avx2_core(const double *__restrict x_base, const double *__restrict y_base, double y_scale,
                                   const double *__restrict err, int n_rows, int step_arg, int P, double eps,
                                   double *__restrict Gw, double *__restrict rw) noexcept {
        constexpr int kTBlock = 256;
        alignas(32) double wi_buf[kTBlock];
        alignas(32) double wy_buf[kTBlock];
        alignas(32) double wx0[kTBlock];
        alignas(32) double wx1[kTBlock];
        alignas(32) double wx2[kTBlock];
        alignas(32) double wx3[kTBlock];
        int const step = (FixedStep > 0) ? FixedStep : step_arg;
        size_t const step_u = (FixedStep > 0) ? static_cast<size_t>(FixedStep) : static_cast<size_t>(step_arg);
        size_t const P_u = static_cast<size_t>(P);

        for (int t0 = 0; t0 < n_rows; t0 += kTBlock * step) {
            int m = 0;
            for (int t = t0; t < n_rows && m < kTBlock; t += step, ++m) {
                double const wi = 1.0 / (eps + err[t]);
                wi_buf[m] = wi;
                wy_buf[m] = (wi * y_scale) * y_base[t];
            }
            const double *__restrict xb0 = x_base + t0;

            int r = 0;
            for (; r + 3 < P; r += 4) {
                __m256d vr = _mm256_loadu_pd(rw + r);
                for (int k = 0; k < m; ++k) {
                    const double *__restrict xv = xb0 + static_cast<size_t>(k) * step_u + static_cast<size_t>(r);
                    vr = _mm256_add_pd(vr, _mm256_mul_pd(_mm256_set1_pd(wy_buf[k]), _mm256_loadu_pd(xv)));
                }
                _mm256_storeu_pd(rw + r, vr);
            }
            for (; r < P; ++r) {
                double acc = rw[r];
                for (int k = 0; k < m; ++k) {
                    acc += wy_buf[k] * xb0[static_cast<size_t>(k) * step_u + static_cast<size_t>(r)];
                }
                rw[r] = acc;
            }

            r = 0;
            for (; r + 3 < P; r += 4) {
                size_t const ru = static_cast<size_t>(r);
                double *__restrict Gr0 = Gw + ru * P_u;
                double *__restrict Gr1 = Gr0 + P_u;
                double *__restrict Gr2 = Gr1 + P_u;
                double *__restrict Gr3 = Gr2 + P_u;

                for (int k = 0; k < m; ++k) {
                    double const wi = wi_buf[k];
                    const double *__restrict xvr = xb0 + static_cast<size_t>(k) * step_u + ru;
                    wx0[k] = wi * xvr[0];
                    wx1[k] = wi * xvr[1];
                    wx2[k] = wi * xvr[2];
                    wx3[k] = wi * xvr[3];
                }

                // Diagonal 4x4 block (only upper-triangular lanes c >= row are stored back).
                {
                    __m256d g0 = _mm256_loadu_pd(Gr0 + ru);
                    __m256d g1 = _mm256_set_pd(Gr1[ru + 3u], Gr1[ru + 2u], Gr1[ru + 1u], 0.0);
                    __m256d g2 = _mm256_set_pd(Gr2[ru + 3u], Gr2[ru + 2u], 0.0, 0.0);
                    __m256d g3 = _mm256_set_pd(Gr3[ru + 3u], 0.0, 0.0, 0.0);
                    for (int k = 0; k < m; ++k) {
                        __m256d const xc = _mm256_loadu_pd(xb0 + static_cast<size_t>(k) * step_u + ru);
                        g0 = _mm256_add_pd(g0, _mm256_mul_pd(_mm256_set1_pd(wx0[k]), xc));
                        g1 = _mm256_add_pd(g1, _mm256_mul_pd(_mm256_set1_pd(wx1[k]), xc));
                        g2 = _mm256_add_pd(g2, _mm256_mul_pd(_mm256_set1_pd(wx2[k]), xc));
                        g3 = _mm256_add_pd(g3, _mm256_mul_pd(_mm256_set1_pd(wx3[k]), xc));
                    }
                    alignas(32) double tmp[4];
                    _mm256_storeu_pd(Gr0 + ru, g0);
                    _mm256_store_pd(tmp, g1);
                    Gr1[ru + 1u] = tmp[1];
                    Gr1[ru + 2u] = tmp[2];
                    Gr1[ru + 3u] = tmp[3];
                    _mm256_store_pd(tmp, g2);
                    Gr2[ru + 2u] = tmp[2];
                    Gr2[ru + 3u] = tmp[3];
                    _mm256_store_pd(tmp, g3);
                    Gr3[ru + 3u] = tmp[3];
                }

                // Off-diagonal 4x8 tiles (zero vpermq).
                int c = r + 4;
                for (; c + 7 < P; c += 8) {
                    size_t const cu = static_cast<size_t>(c);
                    __m256d g00 = _mm256_loadu_pd(Gr0 + cu);
                    __m256d g01 = _mm256_loadu_pd(Gr0 + cu + 4u);
                    __m256d g10 = _mm256_loadu_pd(Gr1 + cu);
                    __m256d g11 = _mm256_loadu_pd(Gr1 + cu + 4u);
                    __m256d g20 = _mm256_loadu_pd(Gr2 + cu);
                    __m256d g21 = _mm256_loadu_pd(Gr2 + cu + 4u);
                    __m256d g30 = _mm256_loadu_pd(Gr3 + cu);
                    __m256d g31 = _mm256_loadu_pd(Gr3 + cu + 4u);
                    for (int k = 0; k < m; ++k) {
                        const double *__restrict xvc = xb0 + static_cast<size_t>(k) * step_u + cu;
                        __m256d const xc0 = _mm256_loadu_pd(xvc);
                        __m256d const xc1 = _mm256_loadu_pd(xvc + 4u);
                        __m256d const w0 = _mm256_set1_pd(wx0[k]);
                        __m256d const w1 = _mm256_set1_pd(wx1[k]);
                        __m256d const w2 = _mm256_set1_pd(wx2[k]);
                        __m256d const w3 = _mm256_set1_pd(wx3[k]);
                        g00 = _mm256_add_pd(g00, _mm256_mul_pd(w0, xc0));
                        g01 = _mm256_add_pd(g01, _mm256_mul_pd(w0, xc1));
                        g10 = _mm256_add_pd(g10, _mm256_mul_pd(w1, xc0));
                        g11 = _mm256_add_pd(g11, _mm256_mul_pd(w1, xc1));
                        g20 = _mm256_add_pd(g20, _mm256_mul_pd(w2, xc0));
                        g21 = _mm256_add_pd(g21, _mm256_mul_pd(w2, xc1));
                        g30 = _mm256_add_pd(g30, _mm256_mul_pd(w3, xc0));
                        g31 = _mm256_add_pd(g31, _mm256_mul_pd(w3, xc1));
                    }
                    _mm256_storeu_pd(Gr0 + cu, g00);
                    _mm256_storeu_pd(Gr0 + cu + 4u, g01);
                    _mm256_storeu_pd(Gr1 + cu, g10);
                    _mm256_storeu_pd(Gr1 + cu + 4u, g11);
                    _mm256_storeu_pd(Gr2 + cu, g20);
                    _mm256_storeu_pd(Gr2 + cu + 4u, g21);
                    _mm256_storeu_pd(Gr3 + cu, g30);
                    _mm256_storeu_pd(Gr3 + cu + 4u, g31);
                }

                // Off-diagonal 4x4 tile (zero vpermq).
                if (c + 3 < P) {
                    size_t const cu = static_cast<size_t>(c);
                    __m256d g0 = _mm256_loadu_pd(Gr0 + cu);
                    __m256d g1 = _mm256_loadu_pd(Gr1 + cu);
                    __m256d g2 = _mm256_loadu_pd(Gr2 + cu);
                    __m256d g3 = _mm256_loadu_pd(Gr3 + cu);
                    for (int k = 0; k < m; ++k) {
                        __m256d const xc = _mm256_loadu_pd(xb0 + static_cast<size_t>(k) * step_u + cu);
                        g0 = _mm256_add_pd(g0, _mm256_mul_pd(_mm256_set1_pd(wx0[k]), xc));
                        g1 = _mm256_add_pd(g1, _mm256_mul_pd(_mm256_set1_pd(wx1[k]), xc));
                        g2 = _mm256_add_pd(g2, _mm256_mul_pd(_mm256_set1_pd(wx2[k]), xc));
                        g3 = _mm256_add_pd(g3, _mm256_mul_pd(_mm256_set1_pd(wx3[k]), xc));
                    }
                    _mm256_storeu_pd(Gr0 + cu, g0);
                    _mm256_storeu_pd(Gr1 + cu, g1);
                    _mm256_storeu_pd(Gr2 + cu, g2);
                    _mm256_storeu_pd(Gr3 + cu, g3);
                    c += 4;
                }

                // Remaining 1..3 columns for rows r..r+3.
                for (; c < P; ++c) {
                    size_t const cu = static_cast<size_t>(c);
                    __m256d g_col = _mm256_set_pd(Gr3[cu], Gr2[cu], Gr1[cu], Gr0[cu]);
                    for (int k = 0; k < m; ++k) {
                        __m256d const wvr = _mm256_set_pd(wx3[k], wx2[k], wx1[k], wx0[k]);
                        g_col = _mm256_add_pd(
                            g_col, _mm256_mul_pd(wvr, _mm256_set1_pd(xb0[static_cast<size_t>(k) * step_u + cu])));
                    }
                    alignas(32) double tmp[4];
                    _mm256_store_pd(tmp, g_col);
                    Gr0[cu] = tmp[0];
                    Gr1[cu] = tmp[1];
                    Gr2[cu] = tmp[2];
                    Gr3[cu] = tmp[3];
                }
            }

            // Remaining 0..3 tail rows.
            for (; r < P; ++r) {
                size_t const ru = static_cast<size_t>(r);
                double *__restrict Gr = Gw + ru * P_u;
                int c = r;
                for (; c + 3 < P; c += 4) {
                    size_t const cu = static_cast<size_t>(c);
                    __m256d vg = _mm256_loadu_pd(Gr + cu);
                    for (int k = 0; k < m; ++k) {
                        const double *__restrict xv = xb0 + static_cast<size_t>(k) * step_u;
                        __m256d const vwvr = _mm256_set1_pd(wi_buf[k] * xv[ru]);
                        vg = _mm256_add_pd(vg, _mm256_mul_pd(vwvr, _mm256_loadu_pd(xv + cu)));
                    }
                    _mm256_storeu_pd(Gr + cu, vg);
                }
                for (; c < P; ++c) {
                    size_t const cu = static_cast<size_t>(c);
                    double acc = Gr[cu];
                    for (int k = 0; k < m; ++k) {
                        const double *__restrict xv = xb0 + static_cast<size_t>(k) * step_u;
                        acc += (wi_buf[k] * xv[ru]) * xv[cu];
                    }
                    Gr[cu] = acc;
                }
            }
        }
    }

    inline void irls_accum_gram_avx2(const double *__restrict x_base, const double *__restrict y_base, double y_scale,
                                     const double *__restrict err, int n_rows, int step, int P, double eps,
                                     double *__restrict Gw, double *__restrict rw) noexcept {
        if (step == 1) {
            irls_accum_gram_avx2_core<1>(x_base, y_base, y_scale, err, n_rows, 1, P, eps, Gw, rw);
        } else if (step == 2) {
            irls_accum_gram_avx2_core<2>(x_base, y_base, y_scale, err, n_rows, 2, P, eps, Gw, rw);
        } else {
            irls_accum_gram_avx2_core<0>(x_base, y_base, y_scale, err, n_rows, step, P, eps, Gw, rw);
        }
    }

#endif

#if TAK_ARM_NEON
    template <bool HasClamp>
    bool lpc_fwd_i16_neon_core(const int16_t *__restrict hist_x16, const int64_t *__restrict raw_x, int count,
                               const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp,
                               int64_t *__restrict e_out) noexcept {
        int const P = lpc.order;
        int const qbits = lpc.qbits;
        int const n_ovf = lpc.n_ovf;
        int const p_pad = (P + 15) & ~15;
        alignas(16) int16_t local_fpad[256];
        LpcChunk local_chunks[16];
        const int16_t *fpad = lpc.c_rev16.data();
        const LpcChunk *chunks = lpc.chunks.data();
        int n_chunks = lpc.n_chunks;
        if (n_chunks <= 0) {
            std::memcpy(local_fpad, lpc.c_rev16.data(), static_cast<size_t>(P) * sizeof(int16_t));
            std::memset(local_fpad + P, 0, static_cast<size_t>(p_pad - P) * sizeof(int16_t));
            n_chunks = build_lpc_i16_chunks(local_fpad, p_pad, local_chunks);
            fpad = local_fpad;
            chunks = local_chunks;
        }
        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        int64_t const clo = clamp.lo, chi = clamp.hi;
        bool ovf = false;

        auto emit_res = [&](int idx, int64_t psum) noexcept {
            int64_t pred = psum >> rshift;
            if constexpr (HasClamp) pred = std::clamp(pred, clo, chi);
            int64_t const r = raw_x[idx] - pred;
            if (residual_exceeds_38(r)) ovf = true;
            e_out[idx] = r;
        };

        int i = 0;
        for (; i + 3 < count; i += 4) {
            const int16_t *r0 = hist_x16 + i;
            int64_t p[4] = {bias, bias, bias, bias};
            for (int c = 0; c < n_chunks; ++c) {
                if (chunks[c].wide64) {
                    for (int jb = chunks[c].j0; jb < chunks[c].j1; jb += 8) {
                        int16x8_t const vf = vld1q_s16(fpad + jb);
                        int16x4_t const vf_lo = vget_low_s16(vf);
                        int16x8_t const vx0 = vld1q_s16(r0 + jb);
                        int16x8_t const vx8 = vld1q_s16(r0 + jb + 8);
                        int16x8_t const vx1 = vextq_s16(vx0, vx8, 1);
                        int16x8_t const vx2 = vextq_s16(vx0, vx8, 2);
                        int16x8_t const vx3 = vextq_s16(vx0, vx8, 3);
                        auto dot8 = [&](int16x8_t vx) noexcept -> int64_t {
                            int32x4_t const prod = vmlal_high_s16(vmull_s16(vf_lo, vget_low_s16(vx)), vf, vx);
                            return vaddvq_s64(vpaddlq_s32(prod));
                        };
                        p[0] += dot8(vx0);
                        p[1] += dot8(vx1);
                        p[2] += dot8(vx2);
                        p[3] += dot8(vx3);
                    }
                } else {
                    int32x4_t a0 = vdupq_n_s32(0);
                    int32x4_t a1 = vdupq_n_s32(0);
                    int32x4_t a2 = vdupq_n_s32(0);
                    int32x4_t a3 = vdupq_n_s32(0);
                    for (int j = chunks[c].j0; j < chunks[c].j1; j += 8) {
                        int16x8_t const vf = vld1q_s16(fpad + j);
                        int16x4_t const vf_lo = vget_low_s16(vf);
                        int16x8_t const vx0 = vld1q_s16(r0 + j);
                        int16x8_t const vx8 = vld1q_s16(r0 + j + 8);
                        int16x8_t const vx1 = vextq_s16(vx0, vx8, 1);
                        int16x8_t const vx2 = vextq_s16(vx0, vx8, 2);
                        int16x8_t const vx3 = vextq_s16(vx0, vx8, 3);
                        a0 = vmlal_high_s16(vmlal_s16(a0, vf_lo, vget_low_s16(vx0)), vf, vx0);
                        a1 = vmlal_high_s16(vmlal_s16(a1, vf_lo, vget_low_s16(vx1)), vf, vx1);
                        a2 = vmlal_high_s16(vmlal_s16(a2, vf_lo, vget_low_s16(vx2)), vf, vx2);
                        a3 = vmlal_high_s16(vmlal_s16(a3, vf_lo, vget_low_s16(vx3)), vf, vx3);
                    }
                    p[0] += static_cast<int64_t>(vaddvq_s32(a0));
                    p[1] += static_cast<int64_t>(vaddvq_s32(a1));
                    p[2] += static_cast<int64_t>(vaddvq_s32(a2));
                    p[3] += static_cast<int64_t>(vaddvq_s32(a3));
                }
            }
            if (n_ovf > 0) {
                for (int u = 0; u < n_ovf; ++u) {
                    int const oi = lpc.ovf_idx[static_cast<size_t>(u)];
                    int64_t const rem = static_cast<int64_t>(lpc.ovf_rem[static_cast<size_t>(u)]);
                    const int16_t *rp = r0 + oi;
                    p[0] += rem * static_cast<int64_t>(rp[0]);
                    p[1] += rem * static_cast<int64_t>(rp[1]);
                    p[2] += rem * static_cast<int64_t>(rp[2]);
                    p[3] += rem * static_cast<int64_t>(rp[3]);
                }
            }
            emit_res(i + 0, p[0]);
            emit_res(i + 1, p[1]);
            emit_res(i + 2, p[2]);
            emit_res(i + 3, p[3]);
        }

        const int32_t *cr32 = lpc.c_rev32.data();
        for (; i < count; ++i) {
            const int16_t *r0 = hist_x16 + i;
            int64_t v = bias;
            for (int j = 0; j < P; ++j) v += static_cast<int64_t>(cr32[j]) * static_cast<int64_t>(r0[j]);
            emit_res(i, v);
        }
        return !ovf;
    }

    inline bool lpc_fwd_i16_neon(const int16_t *__restrict hist_x16, const int64_t *__restrict raw_x, int count,
                                 const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp,
                                 int64_t *__restrict e_out) noexcept {
        return clamp.active ? lpc_fwd_i16_neon_core<true>(hist_x16, raw_x, count, lpc, dshift, clamp, e_out)
                            : lpc_fwd_i16_neon_core<false>(hist_x16, raw_x, count, lpc, dshift, clamp, e_out);
    }

    template <bool HasClamp>
    bool lpc_inv_i16_neon(int64_t *__restrict full_dst, int start_gi, int end_gi, const ExpandedLpc &lpc, int qbits,
                          int dshift, const RangeClamp &clamp) {
        int const P = lpc.order;
        if (P < 5 || P > 256 || !lpc.fits_i16) return false;
        const int16_t *c_rev16 = lpc.c_rev16.data();
        const int32_t *c_rev32 = lpc.c_rev32.data();
        int const n_ovf = lpc.n_ovf;
        int const p_pad = (P + 15) & ~15;

        constexpr int kHistCap = 4096;
        alignas(16) int16_t hist[kHistCap]{};
        for (int j = 0; j < P; ++j) {
            int64_t const hv = full_dst[start_gi - P + j] >> dshift;
            if (hv < -32768LL || hv > 32767LL) return false;
            hist[j] = static_cast<int16_t>(hv);
        }

        alignas(16) int16_t local_fpad[256];
        LpcChunk local_chunks[16];
        const int16_t *fpad = c_rev16;
        const LpcChunk *chunks = lpc.chunks.data();
        int n_chunks = lpc.n_chunks;
        if (n_chunks <= 0) {
            std::memcpy(local_fpad, c_rev16, static_cast<size_t>(P) * sizeof(int16_t));
            std::memset(local_fpad + P, 0, static_cast<size_t>(p_pad - P) * sizeof(int16_t));
            n_chunks = build_lpc_i16_chunks(local_fpad, p_pad, local_chunks);
            fpad = local_fpad;
            chunks = local_chunks;
        }
        bool const single_i32_chunk = (n_chunks == 1 && !chunks[0].wide64);

        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        int64_t const f1 = (P >= 1) ? static_cast<int64_t>(c_rev32[P - 1]) : 0LL;
        int64_t const f2 = (P >= 2) ? static_cast<int64_t>(c_rev32[P - 2]) : 0LL;
        int64_t const f3 = (P >= 3) ? static_cast<int64_t>(c_rev32[P - 3]) : 0LL;
        int64_t const f4 = (P >= 4) ? static_cast<int64_t>(c_rev32[P - 4]) : 0LL;
        int64_t const f5 = (P >= 5) ? static_cast<int64_t>(c_rev32[P - 5]) : 0LL;
        int64_t const f6 = (P >= 6) ? static_cast<int64_t>(c_rev32[P - 6]) : 0LL;
        int64_t const f7 = (P >= 7) ? static_cast<int64_t>(c_rev32[P - 7]) : 0LL;

        int const y = kHistCap - p_pad - 32;
        int gi = start_gi;
        int rem = end_gi - start_gi;
        int16x8_t const v_zero16 = vdupq_n_s16(0);
        bool const need_extra_zero = (p_pad > P);

        auto finish_scalar_fallback = [&](int from_gi) {
            for (int g = from_gi; g < end_gi; ++g) {
                Int128 sum(bias);
                const int64_t *xp = full_dst + (g - P);
                for (int m = 0; m < P; ++m) sum.add_mul(static_cast<int64_t>(c_rev32[m]), xp[m] >> dshift);
                full_dst[g] = lpc_finish_sample_i128<HasClamp>(full_dst[g], sum, rshift, clamp);
            }
        };

        while (rem > 0) {
            int const tmp = std::min(y, rem);
            int i = 0;
            for (; i + 7 < tmp; i += 8) {
                vst1q_s16(hist + i + P, v_zero16);
                if (need_extra_zero) {
                    vst1q_s16(hist + i + P + 8, v_zero16);
                    vst1q_s16(hist + i + P + 16, v_zero16);
                }
                const int16_t *r0 = hist + i;
                alignas(16) int64_t p[8] = {bias, bias, bias, bias, bias, bias, bias, bias};

                auto accum_i32_range = [&](int j0, int j1) noexcept {
                    int32x4_t a0 = vdupq_n_s32(0);
                    int32x4_t a1 = vdupq_n_s32(0);
                    int32x4_t a2 = vdupq_n_s32(0);
                    int32x4_t a3 = vdupq_n_s32(0);
                    int32x4_t a4 = vdupq_n_s32(0);
                    int32x4_t a5 = vdupq_n_s32(0);
                    int32x4_t a6 = vdupq_n_s32(0);
                    int32x4_t a7 = vdupq_n_s32(0);
                    for (int j = j0; j < j1; j += 8) {
                        int16x8_t const vf = vld1q_s16(fpad + j);
                        int16x4_t const vf_lo = vget_low_s16(vf);
                        int16x8_t const vx0 = vld1q_s16(r0 + j);
                        int16x8_t const vx8 = vld1q_s16(r0 + j + 8);
                        int16x8_t const vx1 = vextq_s16(vx0, vx8, 1);
                        int16x8_t const vx2 = vextq_s16(vx0, vx8, 2);
                        int16x8_t const vx3 = vextq_s16(vx0, vx8, 3);
                        int16x8_t const vx4 = vextq_s16(vx0, vx8, 4);
                        int16x8_t const vx5 = vextq_s16(vx0, vx8, 5);
                        int16x8_t const vx6 = vextq_s16(vx0, vx8, 6);
                        int16x8_t const vx7 = vextq_s16(vx0, vx8, 7);
                        a0 = vmlal_high_s16(vmlal_s16(a0, vf_lo, vget_low_s16(vx0)), vf, vx0);
                        a1 = vmlal_high_s16(vmlal_s16(a1, vf_lo, vget_low_s16(vx1)), vf, vx1);
                        a2 = vmlal_high_s16(vmlal_s16(a2, vf_lo, vget_low_s16(vx2)), vf, vx2);
                        a3 = vmlal_high_s16(vmlal_s16(a3, vf_lo, vget_low_s16(vx3)), vf, vx3);
                        a4 = vmlal_high_s16(vmlal_s16(a4, vf_lo, vget_low_s16(vx4)), vf, vx4);
                        a5 = vmlal_high_s16(vmlal_s16(a5, vf_lo, vget_low_s16(vx5)), vf, vx5);
                        a6 = vmlal_high_s16(vmlal_s16(a6, vf_lo, vget_low_s16(vx6)), vf, vx6);
                        a7 = vmlal_high_s16(vmlal_s16(a7, vf_lo, vget_low_s16(vx7)), vf, vx7);
                    }
                    p[0] += static_cast<int64_t>(vaddvq_s32(a0));
                    p[1] += static_cast<int64_t>(vaddvq_s32(a1));
                    p[2] += static_cast<int64_t>(vaddvq_s32(a2));
                    p[3] += static_cast<int64_t>(vaddvq_s32(a3));
                    p[4] += static_cast<int64_t>(vaddvq_s32(a4));
                    p[5] += static_cast<int64_t>(vaddvq_s32(a5));
                    p[6] += static_cast<int64_t>(vaddvq_s32(a6));
                    p[7] += static_cast<int64_t>(vaddvq_s32(a7));
                };

                if (single_i32_chunk) {
                    accum_i32_range(0, p_pad);
                } else {
                    for (int c = 0; c < n_chunks; ++c) {
                        if (chunks[c].wide64) {
                            for (int jb = chunks[c].j0; jb < chunks[c].j1; jb += 8) {
                                int16x8_t const vf = vld1q_s16(fpad + jb);
                                int16x4_t const vf_lo = vget_low_s16(vf);
                                int16x8_t const vx0 = vld1q_s16(r0 + jb);
                                int16x8_t const vx8 = vld1q_s16(r0 + jb + 8);
                                int16x8_t const vx1 = vextq_s16(vx0, vx8, 1);
                                int16x8_t const vx2 = vextq_s16(vx0, vx8, 2);
                                int16x8_t const vx3 = vextq_s16(vx0, vx8, 3);
                                int16x8_t const vx4 = vextq_s16(vx0, vx8, 4);
                                int16x8_t const vx5 = vextq_s16(vx0, vx8, 5);
                                int16x8_t const vx6 = vextq_s16(vx0, vx8, 6);
                                int16x8_t const vx7 = vextq_s16(vx0, vx8, 7);
                                auto dot8 = [&](int16x8_t vx) noexcept -> int64_t {
                                    int32x4_t const prod = vmlal_high_s16(vmull_s16(vf_lo, vget_low_s16(vx)), vf, vx);
                                    return vaddvq_s64(vpaddlq_s32(prod));
                                };
                                p[0] += dot8(vx0);
                                p[1] += dot8(vx1);
                                p[2] += dot8(vx2);
                                p[3] += dot8(vx3);
                                p[4] += dot8(vx4);
                                p[5] += dot8(vx5);
                                p[6] += dot8(vx6);
                                p[7] += dot8(vx7);
                            }
                        } else {
                            accum_i32_range(chunks[c].j0, chunks[c].j1);
                        }
                    }
                }

                for (int u = 0; u < n_ovf; ++u) {
                    int const oi = lpc.ovf_idx[static_cast<size_t>(u)];
                    int64_t const orem = static_cast<int64_t>(lpc.ovf_rem[static_cast<size_t>(u)]);
                    const int16_t *rp = r0 + oi;
                    p[0] += orem * static_cast<int64_t>(rp[0]);
                    p[1] += orem * static_cast<int64_t>(rp[1]);
                    p[2] += orem * static_cast<int64_t>(rp[2]);
                    p[3] += orem * static_cast<int64_t>(rp[3]);
                    p[4] += orem * static_cast<int64_t>(rp[4]);
                    p[5] += orem * static_cast<int64_t>(rp[5]);
                    p[6] += orem * static_cast<int64_t>(rp[6]);
                    p[7] += orem * static_cast<int64_t>(rp[7]);
                }

                auto step_k = [&](int k, int64_t &nr_out) -> bool {
                    int64_t pred = p[k] >> rshift;
                    if constexpr (HasClamp) pred = std::clamp(pred, clamp.lo, clamp.hi);
                    int64_t const sample = full_dst[gi + k] + pred;
                    int64_t const s_sh = sample >> dshift;
                    if (static_cast<uint64_t>(s_sh) + 32768ULL > 65535ULL) [[unlikely]] {
                        if (exceeds_safety_limit(sample, kSampleSafetyLimit))
                            throw std::runtime_error("TAK-X dense LPC IIR overflow");
                        full_dst[gi + k] = sample;
                        finish_scalar_fallback(gi + k + 1);
                        return false;
                    }
                    full_dst[gi + k] = sample;
                    hist[i + P + k] = static_cast<int16_t>(s_sh);
                    nr_out = s_sh;
                    return true;
                };

                int64_t nr = 0;
                if (!step_k(0, nr)) return true;
                p[1] += nr * f1;
                p[2] += nr * f2;
                p[3] += nr * f3;
                p[4] += nr * f4;
                p[5] += nr * f5;
                p[6] += nr * f6;
                p[7] += nr * f7;

                if (!step_k(1, nr)) return true;
                p[2] += nr * f1;
                p[3] += nr * f2;
                p[4] += nr * f3;
                p[5] += nr * f4;
                p[6] += nr * f5;
                p[7] += nr * f6;

                if (!step_k(2, nr)) return true;
                p[3] += nr * f1;
                p[4] += nr * f2;
                p[5] += nr * f3;
                p[6] += nr * f4;
                p[7] += nr * f5;

                if (!step_k(3, nr)) return true;
                p[4] += nr * f1;
                p[5] += nr * f2;
                p[6] += nr * f3;
                p[7] += nr * f4;

                if (!step_k(4, nr)) return true;
                p[5] += nr * f1;
                p[6] += nr * f2;
                p[7] += nr * f3;

                if (!step_k(5, nr)) return true;
                p[6] += nr * f1;
                p[7] += nr * f2;

                if (!step_k(6, nr)) return true;
                p[7] += nr * f1;

                if (!step_k(7, nr)) return true;
                gi += 8;
            }
            for (; i < tmp; ++i) {
                int64_t sum = bias;
                const int16_t *r0 = hist + i;
                for (int m = 0; m < P; ++m) sum += static_cast<int64_t>(c_rev32[m]) * static_cast<int64_t>(r0[m]);
                int64_t pred = sum >> rshift;
                if constexpr (HasClamp) pred = std::clamp(pred, clamp.lo, clamp.hi);
                int64_t const sample = full_dst[gi] + pred;
                int64_t const s_sh = sample >> dshift;
                if (static_cast<uint64_t>(s_sh) + 32768ULL > 65535ULL) [[unlikely]] {
                    if (exceeds_safety_limit(sample, kSampleSafetyLimit))
                        throw std::runtime_error("TAK-X dense LPC IIR overflow");
                    full_dst[gi] = sample;
                    finish_scalar_fallback(gi + 1);
                    return true;
                }
                full_dst[gi] = sample;
                hist[P + i] = static_cast<int16_t>(s_sh);
                ++gi;
            }
            rem -= tmp;
            if (rem > 0) {
                std::memmove(hist, hist + tmp, static_cast<size_t>(P) * sizeof(int16_t));
            }
        }
        return true;
    }

    template <bool HasClamp>
    bool lpc_inv_i32_neon(int64_t *__restrict full_dst, int start_gi, int end_gi, const ExpandedLpc &lpc, int qbits,
                          int dshift, const RangeClamp &clamp) {
        int const P = lpc.order;
        if (P < 5 || P > 256 || lpc.sum_abs > (1LL << 32)) return false;
        const int32_t *cr = lpc.c_rev32.data();
        int const p_pad = (P + 3) & ~3;

        constexpr int kHistCap = 4096;
        alignas(16) int32_t hist[kHistCap]{};
        for (int j = 0; j < P; ++j) {
            int64_t const hv = full_dst[start_gi - P + j] >> dshift;
            if (hv < -2147483647LL || hv > 2147483647LL) return false;
            hist[j] = static_cast<int32_t>(hv);
        }

        alignas(16) int32_t fpad[256]{};
        std::memcpy(fpad, cr, static_cast<size_t>(P) * sizeof(int32_t));

        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        int64_t const f1 = static_cast<int64_t>(cr[P - 1]);
        int64_t const f2 = static_cast<int64_t>(cr[P - 2]);
        int64_t const f3 = static_cast<int64_t>(cr[P - 3]);
        int const y = kHistCap - p_pad - 16;
        int gi = start_gi;
        int rem = end_gi - start_gi;
        int32x4_t const v_zero32 = vdupq_n_s32(0);

        auto finish_scalar_fallback = [&](int from_gi) {
            for (int g = from_gi; g < end_gi; ++g) {
                Int128 sum(bias);
                const int64_t *xp = full_dst + (g - P);
                for (int m = 0; m < P; ++m) sum.add_mul(static_cast<int64_t>(cr[m]), xp[m] >> dshift);
                full_dst[g] = lpc_finish_sample_i128<HasClamp>(full_dst[g], sum, rshift, clamp);
            }
        };

        while (rem > 0) {
            int const tmp = std::min(y, rem);
            int i = 0;
            for (; i + 3 < tmp; i += 4) {
                vst1q_s32(hist + i + P, v_zero32);
                if (p_pad > P) {
                    vst1q_s32(hist + i + P + 4, v_zero32);
                }
                const int32_t *r0 = hist + i;
                int64x2_t a0 = vdupq_n_s64(0);
                int64x2_t a1 = vdupq_n_s64(0);
                int64x2_t a2 = vdupq_n_s64(0);
                int64x2_t a3 = vdupq_n_s64(0);
                for (int j = 0; j < p_pad; j += 4) {
                    int32x4_t const vc = vld1q_s32(fpad + j);
                    int32x2_t const vc_lo = vget_low_s32(vc);
                    int32x4_t const x0 = vld1q_s32(r0 + j);
                    int32x4_t const x4 = vld1q_s32(r0 + j + 4);
                    int32x4_t const x1 = vextq_s32(x0, x4, 1);
                    int32x4_t const x2 = vextq_s32(x0, x4, 2);
                    int32x4_t const x3 = vextq_s32(x0, x4, 3);
                    a0 = vmlal_high_s32(vmlal_s32(a0, vget_low_s32(x0), vc_lo), x0, vc);
                    a1 = vmlal_high_s32(vmlal_s32(a1, vget_low_s32(x1), vc_lo), x1, vc);
                    a2 = vmlal_high_s32(vmlal_s32(a2, vget_low_s32(x2), vc_lo), x2, vc);
                    a3 = vmlal_high_s32(vmlal_s32(a3, vget_low_s32(x3), vc_lo), x3, vc);
                }
                int64_t p0 = bias + vaddvq_s64(a0);
                int64_t p1 = bias + vaddvq_s64(a1);
                int64_t p2 = bias + vaddvq_s64(a2);
                int64_t p3 = bias + vaddvq_s64(a3);

                auto step_k = [&](int k, int64_t pk, int64_t &nr_out) -> bool {
                    int64_t pred = pk >> rshift;
                    if constexpr (HasClamp) pred = std::clamp(pred, clamp.lo, clamp.hi);
                    int64_t const sample = full_dst[gi + k] + pred;
                    if (exceeds_safety_limit(sample, kSampleSafetyLimit))
                        throw std::runtime_error("TAK-X dense LPC IIR overflow");
                    full_dst[gi + k] = sample;
                    int64_t const s_sh = sample >> dshift;
                    if (s_sh < -2147483647LL || s_sh > 2147483647LL) [[unlikely]] {
                        finish_scalar_fallback(gi + k + 1);
                        return false;
                    }
                    hist[i + P + k] = static_cast<int32_t>(s_sh);
                    nr_out = s_sh;
                    return true;
                };

                int64_t nr = 0;
                if (!step_k(0, p0, nr)) return true;
                p1 += nr * f1;
                p2 += nr * f2;
                p3 += nr * f3;
                if (!step_k(1, p1, nr)) return true;
                p2 += nr * f1;
                p3 += nr * f2;
                if (!step_k(2, p2, nr)) return true;
                p3 += nr * f1;
                if (!step_k(3, p3, nr)) return true;
                gi += 4;
            }
            for (; i < tmp; ++i) {
                int64_t s64 = bias;
                const int32_t *r0 = hist + i;
                for (int m = 0; m < P; ++m) s64 += static_cast<int64_t>(cr[m]) * static_cast<int64_t>(r0[m]);
                int64_t pred = s64 >> rshift;
                if constexpr (HasClamp) pred = std::clamp(pred, clamp.lo, clamp.hi);
                int64_t const sample = full_dst[gi] + pred;
                if (exceeds_safety_limit(sample, kSampleSafetyLimit))
                    throw std::runtime_error("TAK-X dense LPC IIR overflow");
                full_dst[gi] = sample;
                int64_t const s_sh = sample >> dshift;
                if (s_sh < -2147483647LL || s_sh > 2147483647LL) [[unlikely]] {
                    finish_scalar_fallback(gi + 1);
                    return true;
                }
                hist[P + i] = static_cast<int32_t>(s_sh);
                ++gi;
            }
            rem -= tmp;
            if (rem > 0) {
                std::memmove(hist, hist + tmp, static_cast<size_t>(P) * sizeof(int32_t));
            }
        }
        return true;
    }

    template bool lpc_inv_i16_neon<true>(int64_t *__restrict, int, int, const ExpandedLpc &, int, int,
                                         const RangeClamp &);
    template bool lpc_inv_i16_neon<false>(int64_t *__restrict, int, int, const ExpandedLpc &, int, int,
                                          const RangeClamp &);
    template bool lpc_inv_i32_neon<true>(int64_t *__restrict, int, int, const ExpandedLpc &, int, int,
                                         const RangeClamp &);
    template bool lpc_inv_i32_neon<false>(int64_t *__restrict, int, int, const ExpandedLpc &, int, int,
                                          const RangeClamp &);

    template <bool HasClamp>
    bool lpc_fwd_i32_split15_neon_core(const int16_t *__restrict hist_hi, const int16_t *__restrict hist_lo,
                                       const int32_t *__restrict hist_x32, const int64_t *__restrict raw_x, int count,
                                       const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp,
                                       int64_t *__restrict e_out) noexcept {
        int const P = lpc.order;
        int const qbits = lpc.qbits;
        int const n_ovf = lpc.n_ovf;
        int const p_pad = (P + 15) & ~15;
        alignas(16) int16_t local_fpad[256];
        LpcChunk local_chunks[16];
        const int16_t *fpad = lpc.c_rev16.data();
        const LpcChunk *chunks = lpc.chunks.data();
        int n_chunks = lpc.n_chunks;
        if (n_chunks <= 0) {
            std::memcpy(local_fpad, lpc.c_rev16.data(), static_cast<size_t>(P) * sizeof(int16_t));
            std::memset(local_fpad + P, 0, static_cast<size_t>(p_pad - P) * sizeof(int16_t));
            n_chunks = build_lpc_i16_chunks(local_fpad, p_pad, local_chunks);
            fpad = local_fpad;
            chunks = local_chunks;
        }
        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        int64_t const clo = clamp.lo, chi = clamp.hi;
        bool ovf = false;

        auto emit_res = [&](int idx, int64_t psum) noexcept {
            int64_t pred = psum >> rshift;
            if constexpr (HasClamp) pred = std::clamp(pred, clo, chi);
            int64_t const r = raw_x[idx] - pred;
            if (residual_exceeds_38(r)) ovf = true;
            e_out[idx] = r;
        };

        int i = 0;
        for (; i + 3 < count; i += 4) {
            const int16_t *rh0 = hist_hi + i;
            const int16_t *rl0 = hist_lo + i;
            int64_t p[4] = {bias, bias, bias, bias};
            for (int c = 0; c < n_chunks; ++c) {
                if (chunks[c].wide64) {
                    for (int jb = chunks[c].j0; jb < chunks[c].j1; jb += 8) {
                        int16x8_t const vf = vld1q_s16(fpad + jb);
                        int16x4_t const vf_lo = vget_low_s16(vf);
                        int16x8_t const vh0 = vld1q_s16(rh0 + jb);
                        int16x8_t const vh8 = vld1q_s16(rh0 + jb + 8);
                        int16x8_t const vl0 = vld1q_s16(rl0 + jb);
                        int16x8_t const vl8 = vld1q_s16(rl0 + jb + 8);
                        auto dot8 = [&](int16x8_t vx) noexcept -> int64_t {
                            int32x4_t const prod = vmlal_high_s16(vmull_s16(vf_lo, vget_low_s16(vx)), vf, vx);
                            return vaddvq_s64(vpaddlq_s32(prod));
                        };
                        p[0] += (dot8(vh0) << 15) + dot8(vl0);
                        p[1] += (dot8(vextq_s16(vh0, vh8, 1)) << 15) + dot8(vextq_s16(vl0, vl8, 1));
                        p[2] += (dot8(vextq_s16(vh0, vh8, 2)) << 15) + dot8(vextq_s16(vl0, vl8, 2));
                        p[3] += (dot8(vextq_s16(vh0, vh8, 3)) << 15) + dot8(vextq_s16(vl0, vl8, 3));
                    }
                } else {
                    int32x4_t ah0 = vdupq_n_s32(0), ah1 = vdupq_n_s32(0), ah2 = vdupq_n_s32(0), ah3 = vdupq_n_s32(0);
                    int32x4_t al0 = vdupq_n_s32(0), al1 = vdupq_n_s32(0), al2 = vdupq_n_s32(0), al3 = vdupq_n_s32(0);
                    for (int j = chunks[c].j0; j < chunks[c].j1; j += 8) {
                        int16x8_t const vf = vld1q_s16(fpad + j);
                        int16x4_t const vf_lo = vget_low_s16(vf);
                        int16x8_t const vh0 = vld1q_s16(rh0 + j);
                        int16x8_t const vh8 = vld1q_s16(rh0 + j + 8);
                        int16x8_t const vh1 = vextq_s16(vh0, vh8, 1);
                        int16x8_t const vh2 = vextq_s16(vh0, vh8, 2);
                        int16x8_t const vh3 = vextq_s16(vh0, vh8, 3);
                        ah0 = vmlal_high_s16(vmlal_s16(ah0, vf_lo, vget_low_s16(vh0)), vf, vh0);
                        ah1 = vmlal_high_s16(vmlal_s16(ah1, vf_lo, vget_low_s16(vh1)), vf, vh1);
                        ah2 = vmlal_high_s16(vmlal_s16(ah2, vf_lo, vget_low_s16(vh2)), vf, vh2);
                        ah3 = vmlal_high_s16(vmlal_s16(ah3, vf_lo, vget_low_s16(vh3)), vf, vh3);
                        int16x8_t const vl0 = vld1q_s16(rl0 + j);
                        int16x8_t const vl8 = vld1q_s16(rl0 + j + 8);
                        int16x8_t const vl1 = vextq_s16(vl0, vl8, 1);
                        int16x8_t const vl2 = vextq_s16(vl0, vl8, 2);
                        int16x8_t const vl3 = vextq_s16(vl0, vl8, 3);
                        al0 = vmlal_high_s16(vmlal_s16(al0, vf_lo, vget_low_s16(vl0)), vf, vl0);
                        al1 = vmlal_high_s16(vmlal_s16(al1, vf_lo, vget_low_s16(vl1)), vf, vl1);
                        al2 = vmlal_high_s16(vmlal_s16(al2, vf_lo, vget_low_s16(vl2)), vf, vl2);
                        al3 = vmlal_high_s16(vmlal_s16(al3, vf_lo, vget_low_s16(vl3)), vf, vl3);
                    }
                    p[0] += (static_cast<int64_t>(vaddvq_s32(ah0)) << 15) + static_cast<int64_t>(vaddvq_s32(al0));
                    p[1] += (static_cast<int64_t>(vaddvq_s32(ah1)) << 15) + static_cast<int64_t>(vaddvq_s32(al1));
                    p[2] += (static_cast<int64_t>(vaddvq_s32(ah2)) << 15) + static_cast<int64_t>(vaddvq_s32(al2));
                    p[3] += (static_cast<int64_t>(vaddvq_s32(ah3)) << 15) + static_cast<int64_t>(vaddvq_s32(al3));
                }
            }
            if (n_ovf > 0) {
                const int32_t *rx0 = hist_x32 + i;
                for (int u = 0; u < n_ovf; ++u) {
                    int const oi = lpc.ovf_idx[static_cast<size_t>(u)];
                    int64_t const rem = static_cast<int64_t>(lpc.ovf_rem[static_cast<size_t>(u)]);
                    const int32_t *rp = rx0 + oi;
                    p[0] += rem * static_cast<int64_t>(rp[0]);
                    p[1] += rem * static_cast<int64_t>(rp[1]);
                    p[2] += rem * static_cast<int64_t>(rp[2]);
                    p[3] += rem * static_cast<int64_t>(rp[3]);
                }
            }
            emit_res(i + 0, p[0]);
            emit_res(i + 1, p[1]);
            emit_res(i + 2, p[2]);
            emit_res(i + 3, p[3]);
        }
        const int32_t *cr32 = lpc.c_rev32.data();
        for (; i < count; ++i) {
            const int32_t *r0 = hist_x32 + i;
            int64_t v = bias;
            for (int j = 0; j < P; ++j) v += static_cast<int64_t>(cr32[j]) * static_cast<int64_t>(r0[j]);
            emit_res(i, v);
        }
        return !ovf;
    }

    inline bool lpc_fwd_i32_split15_neon(const int16_t *__restrict hist_hi, const int16_t *__restrict hist_lo,
                                         const int32_t *__restrict hist_x32, const int64_t *__restrict raw_x, int count,
                                         const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp,
                                         int64_t *__restrict e_out) noexcept {
        return clamp.active ? lpc_fwd_i32_split15_neon_core<true>(hist_hi, hist_lo, hist_x32, raw_x, count, lpc, dshift,
                                                                  clamp, e_out)
                            : lpc_fwd_i32_split15_neon_core<false>(hist_hi, hist_lo, hist_x32, raw_x, count, lpc,
                                                                   dshift, clamp, e_out);
    }

    template <bool HasClamp>
    bool lpc_fwd_i32_neon_core(const int32_t *__restrict hist_x32, const int64_t *__restrict raw_x, int count,
                               const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp,
                               int64_t *__restrict e_out) noexcept {
        int const P = lpc.order;
        const int32_t *__restrict cr = lpc.c_rev32.data();
        int const rshift = lpc.qbits - dshift;
        int64_t const bias = lpc_round_bias(lpc.qbits, dshift);
        int64_t const clo = clamp.lo, chi = clamp.hi;
        int64x2_t const vbias = vdupq_n_s64(bias);
        bool ovf = false;

        auto emit_res = [&](int idx, int64_t psum) noexcept {
            int64_t pred = psum >> rshift;
            if constexpr (HasClamp) pred = std::clamp(pred, clo, chi);
            int64_t const r = raw_x[idx] - pred;
            if (residual_exceeds_38(r)) ovf = true;
            e_out[idx] = r;
        };

        int i = 0;
        for (; i + 7 < count; i += 8) {
            const int32_t *__restrict r0 = hist_x32 + i;
            int64x2_t a0 = vbias;
            int64x2_t a1 = vbias;
            int64x2_t a2 = vbias;
            int64x2_t a3 = vbias;
            for (int j = 0; j < P; ++j) {
                int32x4_t const vcq = vdupq_n_s32(cr[j]);
                int32x2_t const vc = vget_low_s32(vcq);
                const int32_t *rj = r0 + j;
                int32x4_t const x0 = vld1q_s32(rj);
                int32x4_t const x1 = vld1q_s32(rj + 4);
                a0 = vmlal_s32(a0, vget_low_s32(x0), vc);
                a1 = vmlal_high_s32(a1, x0, vcq);
                a2 = vmlal_s32(a2, vget_low_s32(x1), vc);
                a3 = vmlal_high_s32(a3, x1, vcq);
            }
            alignas(16) int64_t s[8];
            vst1q_s64(s + 0, a0);
            vst1q_s64(s + 2, a1);
            vst1q_s64(s + 4, a2);
            vst1q_s64(s + 6, a3);
            for (int k = 0; k < 8; ++k) emit_res(i + k, s[k]);
        }
        for (; i < count; ++i) {
            int64_t sum = bias;
            const int32_t *r0 = hist_x32 + i;
            for (int j = 0; j < P; ++j) sum += static_cast<int64_t>(cr[j]) * static_cast<int64_t>(r0[j]);
            emit_res(i, sum);
        }
        return !ovf;
    }

    inline bool lpc_fwd_i32_neon(const int32_t *__restrict hist_x32, const int64_t *__restrict raw_x, int count,
                                 const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp,
                                 int64_t *__restrict e_out) noexcept {
        return clamp.active ? lpc_fwd_i32_neon_core<true>(hist_x32, raw_x, count, lpc, dshift, clamp, e_out)
                            : lpc_fwd_i32_neon_core<false>(hist_x32, raw_x, count, lpc, dshift, clamp, e_out);
    }

    double irls_eval_err_neon(const double *__restrict x_base, const double *__restrict y_base, double y_scale,
                              int n_rows, int step, int P, const double *__restrict a_rev, double *__restrict err_out,
                              int &cnt_out) noexcept {
        double sum_abs = 0.0;
        int cnt = 0;
        int t = 0;
        int const step2 = step * 2;
        for (; t + step < n_rows; t += step2) {
            const double *__restrict x0 = x_base + t;
            const double *__restrict x1 = x0 + step;
            float64x2_t acc = vdupq_n_f64(0.0);
            for (int u = 0; u < P; ++u) {
                float64x2_t const va = vdupq_n_f64(a_rev[u]);
                float64x2_t const vx =
                    (step == 1) ? vld1q_f64(x0 + u) : vcombine_f64(vld1_f64(x0 + u), vld1_f64(x1 + u));
                acc = vaddq_f64(acc, vmulq_f64(va, vx));
            }
            alignas(16) double p[2];
            vst1q_f64(p, acc);
            double const ae0 = std::abs(y_scale * y_base[t] - p[0]);
            double const ae1 = std::abs(y_scale * y_base[t + step] - p[1]);
            err_out[t] = ae0;
            err_out[t + step] = ae1;
            sum_abs += ae0;
            sum_abs += ae1;
            cnt += 2;
        }
        for (; t < n_rows; t += step) {
            const double *xv = x_base + t;
            double pred = 0.0;
            for (int u = 0; u < P; ++u) pred += a_rev[u] * xv[u];
            double const ae = std::abs(y_scale * y_base[t] - pred);
            err_out[t] = ae;
            sum_abs += ae;
            ++cnt;
        }
        cnt_out = cnt;
        return sum_abs;
    }

    void irls_accum_gram_neon(const double *__restrict x_base, const double *__restrict y_base, double y_scale,
                              const double *__restrict err, int n_rows, int step, int P, double eps,
                              double *__restrict Gw, double *__restrict rw) noexcept {
        constexpr int kTBlock = 512;
        alignas(16) double wi_buf[kTBlock];
        alignas(16) double wy_buf[kTBlock];
        size_t const step_u = static_cast<size_t>(step);
        size_t const P_u = static_cast<size_t>(P);

        for (int t0 = 0; t0 < n_rows; t0 += kTBlock * step) {
            int m = 0;
            for (int t = t0; t < n_rows && m < kTBlock; t += step, ++m) {
                double const wi = 1.0 / (eps + err[t]);
                wi_buf[m] = wi;
                wy_buf[m] = (wi * y_scale) * y_base[t];
            }
            const double *__restrict xb0 = x_base + t0;

            int r = 0;
            for (; r + 1 < P; r += 2) {
                float64x2_t vr = vld1q_f64(rw + r);
                for (int k = 0; k < m; ++k) {
                    const double *__restrict xv = xb0 + static_cast<size_t>(k) * step_u + static_cast<size_t>(r);
                    vr = vaddq_f64(vr, vmulq_f64(vdupq_n_f64(wy_buf[k]), vld1q_f64(xv)));
                }
                vst1q_f64(rw + r, vr);
            }
            for (; r < P; ++r) {
                double acc = rw[r];
                for (int k = 0; k < m; ++k) {
                    acc += wy_buf[k] * xb0[static_cast<size_t>(k) * step_u + static_cast<size_t>(r)];
                }
                rw[r] = acc;
            }

            r = 0;
            for (; r + 1 < P; r += 2) {
                size_t const ru = static_cast<size_t>(r);
                double *__restrict Gr0 = Gw + ru * P_u;
                double *__restrict Gr1 = Gr0 + P_u;

                // Diagonal 2x2 block (preserve lower-triangle element Gr1[ru]).
                {
                    float64x2_t g0 = vld1q_f64(Gr0 + ru);
                    double g11 = Gr1[ru + 1u];
                    for (int k = 0; k < m; ++k) {
                        const double *__restrict xvr = xb0 + static_cast<size_t>(k) * step_u + ru;
                        float64x2_t const xc = vld1q_f64(xvr);
                        double const w0 = wi_buf[k] * xvr[0];
                        double const w1 = wi_buf[k] * xvr[1];
                        g0 = vaddq_f64(g0, vmulq_f64(vdupq_n_f64(w0), xc));
                        g11 += w1 * xvr[1];
                    }
                    vst1q_f64(Gr0 + ru, g0);
                    Gr1[ru + 1u] = g11;
                }

                // Off-diagonal 2x4 tiles.
                int c = r + 2;
                for (; c + 3 < P; c += 4) {
                    size_t const cu = static_cast<size_t>(c);
                    float64x2_t g00 = vld1q_f64(Gr0 + cu);
                    float64x2_t g01 = vld1q_f64(Gr0 + cu + 2u);
                    float64x2_t g10 = vld1q_f64(Gr1 + cu);
                    float64x2_t g11 = vld1q_f64(Gr1 + cu + 2u);
                    for (int k = 0; k < m; ++k) {
                        const double *__restrict xv = xb0 + static_cast<size_t>(k) * step_u;
                        float64x2_t const w0 = vdupq_n_f64(wi_buf[k] * xv[ru]);
                        float64x2_t const w1 = vdupq_n_f64(wi_buf[k] * xv[ru + 1u]);
                        float64x2_t const xc0 = vld1q_f64(xv + cu);
                        float64x2_t const xc1 = vld1q_f64(xv + cu + 2u);
                        g00 = vaddq_f64(g00, vmulq_f64(w0, xc0));
                        g01 = vaddq_f64(g01, vmulq_f64(w0, xc1));
                        g10 = vaddq_f64(g10, vmulq_f64(w1, xc0));
                        g11 = vaddq_f64(g11, vmulq_f64(w1, xc1));
                    }
                    vst1q_f64(Gr0 + cu, g00);
                    vst1q_f64(Gr0 + cu + 2u, g01);
                    vst1q_f64(Gr1 + cu, g10);
                    vst1q_f64(Gr1 + cu + 2u, g11);
                }

                // Off-diagonal 2x2 tile.
                if (c + 1 < P) {
                    size_t const cu = static_cast<size_t>(c);
                    float64x2_t g0 = vld1q_f64(Gr0 + cu);
                    float64x2_t g1 = vld1q_f64(Gr1 + cu);
                    for (int k = 0; k < m; ++k) {
                        const double *__restrict xv = xb0 + static_cast<size_t>(k) * step_u;
                        float64x2_t const xc = vld1q_f64(xv + cu);
                        g0 = vaddq_f64(g0, vmulq_f64(vdupq_n_f64(wi_buf[k] * xv[ru]), xc));
                        g1 = vaddq_f64(g1, vmulq_f64(vdupq_n_f64(wi_buf[k] * xv[ru + 1u]), xc));
                    }
                    vst1q_f64(Gr0 + cu, g0);
                    vst1q_f64(Gr1 + cu, g1);
                    c += 2;
                }

                for (; c < P; ++c) {
                    size_t const cu = static_cast<size_t>(c);
                    double a0 = Gr0[cu], a1 = Gr1[cu];
                    for (int k = 0; k < m; ++k) {
                        const double *__restrict xv = xb0 + static_cast<size_t>(k) * step_u;
                        double const xc = xv[cu];
                        a0 += (wi_buf[k] * xv[ru]) * xc;
                        a1 += (wi_buf[k] * xv[ru + 1u]) * xc;
                    }
                    Gr0[cu] = a0;
                    Gr1[cu] = a1;
                }
            }

            for (; r < P; ++r) {
                size_t const ru = static_cast<size_t>(r);
                double *__restrict Gr = Gw + ru * P_u;
                int c = r;
                for (; c + 1 < P; c += 2) {
                    size_t const cu = static_cast<size_t>(c);
                    float64x2_t vg = vld1q_f64(Gr + cu);
                    for (int k = 0; k < m; ++k) {
                        const double *__restrict xv = xb0 + static_cast<size_t>(k) * step_u;
                        vg = vaddq_f64(vg, vmulq_f64(vdupq_n_f64(wi_buf[k] * xv[ru]), vld1q_f64(xv + cu)));
                    }
                    vst1q_f64(Gr + cu, vg);
                }
                for (; c < P; ++c) {
                    size_t const cu = static_cast<size_t>(c);
                    double acc = Gr[cu];
                    for (int k = 0; k < m; ++k) {
                        const double *__restrict xv = xb0 + static_cast<size_t>(k) * step_u;
                        acc += (wi_buf[k] * xv[ru]) * xv[cu];
                    }
                    Gr[cu] = acc;
                }
            }
        }
    }

#endif

    void fill_prepared_lpc_input(const int64_t *full_x, int base, int end, int dshift, PreparedLpcInput &out) {
        out.base = 0;
        out.end = 0;
        out.dshift = dshift;
        out.max_ab = 0;
        out.max_hi = 0;
        out.split_shift = 15;
        out.has_i16 = false;
        out.has_split12 = false;
        out.has_split15 = false;
        if (full_x == nullptr || end <= base) return;
        out.base = base;
        out.end = end;
        int const n = end - base;
        constexpr size_t kPad = 48u;
        size_t const need = static_cast<size_t>(n) + kPad;
        if (out.x32.size() < need) out.x32.resize(need);
        int64_t max_ab = 0;
        const int64_t *src = full_x + base;
        int32_t *dst32 = out.x32.data();
        for (int i = 0; i < n; ++i) {
            int64_t const v = src[i] >> dshift;
            int64_t const av = (v < 0) ? -v : v;
            if (av > max_ab) max_ab = av;
            dst32[i] = static_cast<int32_t>(v);
        }
        std::memset(dst32 + n, 0, kPad * sizeof(int32_t));
        out.max_ab = max_ab;
        if (max_ab <= 32767LL) {
            out.has_i16 = true;
            if (out.x16.size() < need) out.x16.resize(need);
            int16_t *dst16 = out.x16.data();
            for (int i = 0; i < n; ++i) dst16[i] = static_cast<int16_t>(dst32[i]);
            std::memset(dst16 + n, 0, kPad * sizeof(int16_t));
#if TAK_X86_SIMD
        } else if (max_ab <= 134209536LL) {
            // Exact signed split-12 representation: v = (hi << 12) + lo with |hi| <= 32766 and lo in [-2048, 2047].
            out.has_split12 = true;
            out.split_shift = 12;
            if (out.x16_hi.size() < need) out.x16_hi.resize(need);
            if (out.x16_lo.size() < need) out.x16_lo.resize(need);
            int16_t *dst_hi = out.x16_hi.data();
            int16_t *dst_lo = out.x16_lo.data();
            int32_t max_hi = 0;
            for (int i = 0; i < n; ++i) {
                int32_t const v = dst32[i];
                int32_t const lo = static_cast<int32_t>((static_cast<uint32_t>(v) + 2048u) & 4095u) - 2048;
                int32_t const hi = (v - lo) >> 12;
                int32_t const ahi = (hi < 0) ? -hi : hi;
                if (ahi > max_hi) max_hi = ahi;
                dst_lo[i] = static_cast<int16_t>(lo);
                dst_hi[i] = static_cast<int16_t>(hi);
            }
            out.max_hi = max_hi;
            std::memset(dst_hi + n, 0, kPad * sizeof(int16_t));
            std::memset(dst_lo + n, 0, kPad * sizeof(int16_t));
#endif
        } else if (max_ab <= 1073676287LL) {
            // Exact split-15 representation: v = (hi << 15) + lo with |hi| <= 32766 and lo in [0, 32767].
            out.has_split15 = true;
            out.split_shift = 15;
            if (out.x16_hi.size() < need) out.x16_hi.resize(need);
            if (out.x16_lo.size() < need) out.x16_lo.resize(need);
            int16_t *dst_hi = out.x16_hi.data();
            int16_t *dst_lo = out.x16_lo.data();
            int32_t max_hi = 0;
            for (int i = 0; i < n; ++i) {
                int32_t const v = dst32[i];
                int32_t const hi = v >> 15;
                int32_t const ahi = (hi < 0) ? -hi : hi;
                if (ahi > max_hi) max_hi = ahi;
                dst_lo[i] = static_cast<int16_t>(v & 0x7FFF);
                dst_hi[i] = static_cast<int16_t>(hi);
            }
            out.max_hi = max_hi;
            std::memset(dst_hi + n, 0, kPad * sizeof(int16_t));
            std::memset(dst_lo + n, 0, kPad * sizeof(int16_t));
        }
    }

    PreparedLpcInput prepare_lpc_input(const int64_t *full_x, int base, int end, int dshift) {
        PreparedLpcInput out{};
        fill_prepared_lpc_input(full_x, base, end, dshift, out);
        return out;
    }

    bool apply_expanded_lpc_fwd_at(const int64_t *full_x, int pos, int sf_len, const ExpandedLpc &lpc, int dshift,
                                   const RangeClamp &clamp, int64_t *e1_out, const PreparedLpcInput *prep) {
        int const P = lpc.order;
        if (sf_len <= 0) return true;
        if (P == 0) {
            std::memcpy(e1_out, full_x + pos, static_cast<size_t>(sf_len) * sizeof(int64_t));
            return true;
        }

        int const qbits = lpc.qbits;
        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        bool const has_clamp = clamp.active;
        int k = 0;
        if (pos < P) {
            int const warm_end = std::min(sf_len, P - pos);
#if TAK_X86_SIMD
            bool const use_warm_avx2 = (prep != nullptr && prep->dshift == dshift && prep->base == 0 &&
                                        prep->max_ab <= 1073741823LL && takx::simd::cpu_supports_avx2());
#endif
            for (; k < warm_end; ++k) {
                int const gi = pos + k;
                int64_t r = 0;
                if (gi == 0) {
                    r = full_x[0];
                } else if (gi < lpc.prog_len) {
                    int64_t sum = bias;
                    const int32_t *pr = lpc.prog_rev_row(gi);
#if TAK_X86_SIMD
                    if (use_warm_avx2 && gi >= 8) {
                        sum += lpc_dot_i32_avx2(pr, prep->x32.data(), gi);
                    } else
#endif
                    {
                        for (int j = 0; j < gi; ++j) {
                            sum += static_cast<int64_t>(pr[j]) * (full_x[j] >> dshift);
                        }
                    }
                    int64_t pred = sum >> rshift;
                    if (has_clamp) pred = std::clamp(pred, clamp.lo, clamp.hi);
                    r = full_x[gi] - pred;
                } else {
                    int64_t pred = full_x[gi - 1];
                    if (has_clamp) pred = std::clamp(pred, clamp.lo, clamp.hi);
                    r = full_x[gi] - pred;
                }
                if (residual_exceeds_38(r)) return false;
                e1_out[k] = r;
            }
        }

        int const steady_cnt = sf_len - k;
        if (steady_cnt <= 0) return true;

#if TAK_X86_SIMD
        int const steady_gi = pos + k;
        if (lpc.sum_abs > 0 && takx::simd::cpu_supports_avx2()) {
            if (prep != nullptr && prep->dshift == dshift && steady_gi - P >= prep->base && pos + sf_len <= prep->end) {
                size_t const off = static_cast<size_t>(steady_gi - P - prep->base);
                if ((lpc.fits_c_split || lpc.fits_i16) && prep->has_i16) {
                    return lpc_fwd_i16_avx2(prep->x16.data() + off, full_x + steady_gi, steady_cnt, lpc, dshift, clamp,
                                            e1_out + k, static_cast<int32_t>(std::max<int64_t>(1, prep->max_ab)));
                }
                if (prep->max_ab <= 2147483647LL &&
                    static_cast<uint64_t>(prep->max_ab) <= (uint64_t{1} << 60) / static_cast<uint64_t>(lpc.sum_abs) &&
                    prep->has_split12 && split12_faster_than_i32(lpc)) {
                    return lpc_fwd_split12_avx2(prep->x16_hi.data() + off, prep->x16_lo.data() + off,
                                                prep->x32.data() + off, full_x + steady_gi, steady_cnt, lpc, dshift,
                                                clamp, e1_out + k, prep->max_hi);
                }
                if (prep->max_ab <= 2147483647LL &&
                    static_cast<uint64_t>(prep->max_ab) <= (uint64_t{1} << 61) / static_cast<uint64_t>(lpc.sum_abs)) {
                    if (lpc.fits_i16 && prep->has_split15 && P >= 16 && lpc.n_ovf * 3 <= P) {
                        return lpc_fwd_i32_split15_avx2(prep->x16_hi.data() + off, prep->x16_lo.data() + off,
                                                        prep->x32.data() + off, full_x + steady_gi, steady_cnt, lpc,
                                                        dshift, clamp, e1_out + k, prep->max_hi);
                    }
                    return lpc_fwd_i32_avx2(prep->x32.data() + off, full_x + steady_gi, steady_cnt, lpc, dshift, clamp,
                                            e1_out + k);
                }
            }
            int const total_in = P + steady_cnt;
            const int64_t *src = full_x + steady_gi - P;
            size_t const need32 = static_cast<size_t>(total_in) + size_t{16};
            thread_local std::vector<int32_t> tl_x32;
            if (tl_x32.size() < need32) tl_x32.resize(need32, 0);
            int32_t *dst32 = tl_x32.data();
            int64_t max_ab = 0;
            for (int idx = 0; idx < total_in; ++idx) {
                int64_t const v = src[idx] >> dshift;
                int64_t const av = (v < 0) ? -v : v;
                if (av > max_ab) max_ab = av;
                dst32[idx] = static_cast<int32_t>(v);
            }
            if (lpc.fits_i16 && max_ab <= 32767LL) {
                int const p_pad = (P + 15) & ~15;
                size_t const need16 = static_cast<size_t>(p_pad) + static_cast<size_t>(steady_cnt) + size_t{16};
                thread_local std::vector<int16_t> tl_x16;
                if (tl_x16.size() < need16) tl_x16.resize(need16, 0);
                int16_t *dst16 = tl_x16.data();
                for (int idx = 0; idx < total_in; ++idx) dst16[idx] = static_cast<int16_t>(dst32[idx]);
                std::memset(dst16 + total_in, 0, (need16 - static_cast<size_t>(total_in)) * sizeof(int16_t));
                return lpc_fwd_i16_avx2(dst16, full_x + steady_gi, steady_cnt, lpc, dshift, clamp, e1_out + k);
            }
            if (max_ab <= 2147483647LL &&
                static_cast<uint64_t>(max_ab) <= (uint64_t{1} << 61) / static_cast<uint64_t>(lpc.sum_abs)) {
                return lpc_fwd_i32_avx2(dst32, full_x + steady_gi, steady_cnt, lpc, dshift, clamp, e1_out + k);
            }
        }
#elif TAK_ARM_NEON
        int const steady_gi = pos + k;
        if (lpc.sum_abs > 0 && !takx::simd::simd_disabled()) {
            if (prep != nullptr && prep->dshift == dshift && steady_gi - P >= prep->base && pos + sf_len <= prep->end) {
                size_t const off = static_cast<size_t>(steady_gi - P - prep->base);
                if (lpc.fits_i16 && prep->has_i16) {
                    return lpc_fwd_i16_neon(prep->x16.data() + off, full_x + steady_gi, steady_cnt, lpc, dshift, clamp,
                                            e1_out + k);
                }
                if (prep->max_ab <= 2147483647LL &&
                    static_cast<uint64_t>(prep->max_ab) <= (uint64_t{1} << 61) / static_cast<uint64_t>(lpc.sum_abs)) {
                    if (lpc.fits_i16 && prep->has_split15 && P >= 8 && lpc.n_ovf * 3 <= P) {
                        return lpc_fwd_i32_split15_neon(prep->x16_hi.data() + off, prep->x16_lo.data() + off,
                                                        prep->x32.data() + off, full_x + steady_gi, steady_cnt, lpc,
                                                        dshift, clamp, e1_out + k);
                    }
                    return lpc_fwd_i32_neon(prep->x32.data() + off, full_x + steady_gi, steady_cnt, lpc, dshift, clamp,
                                            e1_out + k);
                }
            }
            int64_t max_ab = 0;
            for (int idx = steady_gi - P; idx < pos + sf_len; ++idx) {
                max_ab = std::max(max_ab, std::abs(full_x[idx] >> dshift));
            }
            if (lpc.fits_i16 && max_ab <= 32767LL) {
                int const p_pad = (P + 15) & ~15;
                size_t const need = static_cast<size_t>(p_pad) + static_cast<size_t>(steady_cnt) + size_t{16};
                thread_local std::vector<int16_t> tl_x16;
                if (tl_x16.size() < need) tl_x16.resize(need, 0);
                for (int idx = 0; idx < P + steady_cnt; ++idx) {
                    tl_x16[static_cast<size_t>(idx)] = static_cast<int16_t>(full_x[steady_gi - P + idx] >> dshift);
                }
                std::memset(tl_x16.data() + P + steady_cnt, 0,
                            static_cast<size_t>(need - static_cast<size_t>(P + steady_cnt)) * sizeof(int16_t));
                return lpc_fwd_i16_neon(tl_x16.data(), full_x + steady_gi, steady_cnt, lpc, dshift, clamp, e1_out + k);
            }
            if (max_ab <= 2147483647LL &&
                static_cast<uint64_t>(max_ab) <= (uint64_t{1} << 61) / static_cast<uint64_t>(lpc.sum_abs)) {
                size_t const need = static_cast<size_t>(P) + static_cast<size_t>(steady_cnt) + size_t{16};
                thread_local std::vector<int32_t> tl_x32;
                if (tl_x32.size() < need) tl_x32.resize(need, 0);
                for (int idx = 0; idx < P + steady_cnt; ++idx) {
                    tl_x32[static_cast<size_t>(idx)] = static_cast<int32_t>(full_x[steady_gi - P + idx] >> dshift);
                }
                return lpc_fwd_i32_neon(tl_x32.data(), full_x + steady_gi, steady_cnt, lpc, dshift, clamp, e1_out + k);
            }
        }
#endif
        const int32_t *cr = lpc.c_rev32.data();
        for (; k < sf_len; ++k) {
            int const gi = pos + k;
            int64_t sum = bias;
            const int64_t *xp = full_x + (gi - P);
            for (int j = 0; j < P; ++j) {
                sum += static_cast<int64_t>(cr[j]) * (xp[j] >> dshift);
            }
            int64_t pred = sum >> rshift;
            if (has_clamp) pred = std::clamp(pred, clamp.lo, clamp.hi);
            int64_t const r = full_x[gi] - pred;
            if (residual_exceeds_38(r)) return false;
            e1_out[k] = r;
        }
        return true;
    }

    bool apply_expanded_lpc_fwd_probe(const int64_t *full_x, int pos, const LpcProbeLayout &lay, const ExpandedLpc &lpc,
                                      int dshift, const RangeClamp &clamp, int64_t *probe_out,
                                      const PreparedLpcInput *prep) {
        int const nb = lay.n_blocks;
        if (nb <= 0) return true;
        int const blen = lay.block_len;
        int const P = lpc.order;
        if (P == 0) {
            for (int b = 0; b < nb; ++b) {
                std::memcpy(probe_out + static_cast<std::ptrdiff_t>(b) * static_cast<std::ptrdiff_t>(blen),
                            full_x + pos + lay.offsets[static_cast<size_t>(b)],
                            static_cast<size_t>(blen) * sizeof(int64_t));
            }
            return true;
        }
#if TAK_X86_SIMD
        if (lpc.sum_abs > 0 && prep != nullptr && prep->dshift == dshift &&
            pos + lay.offsets[static_cast<size_t>(nb - 1)] + blen <= prep->end && takx::simd::cpu_supports_avx2()) {
            int const mode =
                ((lpc.fits_c_split || lpc.fits_i16) && prep->has_i16)
                    ? 1
                    : ((prep->max_ab <= 2147483647LL &&
                        static_cast<uint64_t>(prep->max_ab) <=
                            (uint64_t{1} << 60) / static_cast<uint64_t>(lpc.sum_abs) &&
                        prep->has_split12 && split12_faster_than_i32(lpc))
                           ? 4
                           : ((prep->max_ab <= 2147483647LL &&
                               static_cast<uint64_t>(prep->max_ab) <=
                                   (uint64_t{1} << 61) / static_cast<uint64_t>(lpc.sum_abs))
                                  ? ((lpc.fits_i16 && prep->has_split15 && P >= 16 && lpc.n_ovf * 3 <= P) ? 2 : 3)
                                  : 0));
            if (mode != 0) {
                int32_t const max_ab_i32 = static_cast<int32_t>(std::max<int64_t>(1, prep->max_ab));
                auto run_all = [&](auto clamp_tag) {
                    constexpr bool kClamp = decltype(clamp_tag)::value;
                    for (int b = 0; b < nb; ++b) {
                        int const bpos = pos + lay.offsets[static_cast<size_t>(b)];
                        int64_t *dst = probe_out + static_cast<std::ptrdiff_t>(b) * static_cast<std::ptrdiff_t>(blen);
                        if (bpos < P || bpos - P < prep->base) {
                            if (!apply_expanded_lpc_fwd_at(full_x, bpos, blen, lpc, dshift, clamp, dst, prep)) {
                                return false;
                            }
                            continue;
                        }
                        size_t const off = static_cast<size_t>(bpos - P - prep->base);
                        bool ok = false;
                        if (mode == 1) {
                            ok = lpc_fwd_i16_avx2_core<kClamp>(prep->x16.data() + off, full_x + bpos, blen, lpc, dshift,
                                                               clamp, dst, max_ab_i32);
                        } else if (mode == 4) {
                            ok = lpc_fwd_split12_avx2_core<kClamp>(prep->x16_hi.data() + off, prep->x16_lo.data() + off,
                                                                   prep->x32.data() + off, full_x + bpos, blen, lpc,
                                                                   dshift, clamp, dst, prep->max_hi);
                        } else if (mode == 2) {
                            ok = lpc_fwd_i32_split15_avx2_core<kClamp>(
                                prep->x16_hi.data() + off, prep->x16_lo.data() + off, prep->x32.data() + off,
                                full_x + bpos, blen, lpc, dshift, clamp, dst, prep->max_hi);
                        } else {
                            ok = lpc_fwd_i32_avx2_core<kClamp>(prep->x32.data() + off, full_x + bpos, blen, lpc, dshift,
                                                               clamp, dst);
                        }
                        if (!ok) return false;
                    }
                    return true;
                };
                return clamp.active ? run_all(std::true_type{}) : run_all(std::false_type{});
            }
        }
#elif TAK_ARM_NEON
        if (lpc.sum_abs > 0 && prep != nullptr && prep->dshift == dshift &&
            pos + lay.offsets[static_cast<size_t>(nb - 1)] + blen <= prep->end && !takx::simd::simd_disabled()) {
            int const mode =
                (lpc.fits_i16 && prep->has_i16)
                    ? 1
                    : ((prep->max_ab <= 2147483647LL &&
                        static_cast<uint64_t>(prep->max_ab) <= (uint64_t{1} << 61) / static_cast<uint64_t>(lpc.sum_abs))
                           ? ((lpc.fits_i16 && prep->has_split15 && P >= 8 && lpc.n_ovf * 3 <= P) ? 2 : 3)
                           : 0);
            if (mode != 0) {
                for (int b = 0; b < nb; ++b) {
                    int const bpos = pos + lay.offsets[static_cast<size_t>(b)];
                    int64_t *dst = probe_out + static_cast<std::ptrdiff_t>(b) * static_cast<std::ptrdiff_t>(blen);
                    if (bpos < P || bpos - P < prep->base) {
                        if (!apply_expanded_lpc_fwd_at(full_x, bpos, blen, lpc, dshift, clamp, dst, prep)) {
                            return false;
                        }
                        continue;
                    }
                    size_t const off = static_cast<size_t>(bpos - P - prep->base);
                    bool ok = false;
                    if (mode == 1) {
                        ok = lpc_fwd_i16_neon(prep->x16.data() + off, full_x + bpos, blen, lpc, dshift, clamp, dst);
                    } else if (mode == 2) {
                        ok = lpc_fwd_i32_split15_neon(prep->x16_hi.data() + off, prep->x16_lo.data() + off,
                                                      prep->x32.data() + off, full_x + bpos, blen, lpc, dshift, clamp,
                                                      dst);
                    } else {
                        ok = lpc_fwd_i32_neon(prep->x32.data() + off, full_x + bpos, blen, lpc, dshift, clamp, dst);
                    }
                    if (!ok) return false;
                }
                return true;
            }
        }
#endif
        for (int b = 0; b < nb; ++b) {
            std::ptrdiff_t const dst_off = static_cast<std::ptrdiff_t>(b) * static_cast<std::ptrdiff_t>(blen);
            if (!apply_expanded_lpc_fwd_at(full_x, pos + lay.offsets[static_cast<size_t>(b)], blen, lpc, dshift, clamp,
                                           probe_out + dst_off, prep)) {
                return false;
            }
        }
        return true;
    }

#if TAK_X86_SIMD
    template <int NBlocks, bool SumFits>
    TAKX_LPC_AVX2_INLINE void lpc_dot8_i16_hoisted_avx2(const int16_t *__restrict r0, __m256i vf0, __m256i vf1,
                                                        __m256i vf2, __m256i vf3, __m256i &out03,
                                                        __m256i &out47) noexcept {
        __m256i a0 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 0)), vf0);
        __m256i a1 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 1)), vf0);
        __m256i a2 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 2)), vf0);
        __m256i a3 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 3)), vf0);
        __m256i a4 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 4)), vf0);
        __m256i a5 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 5)), vf0);
        __m256i a6 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 6)), vf0);
        __m256i a7 = _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 7)), vf0);
        if constexpr (NBlocks >= 2) {
            const int16_t *r1 = r0 + 16;
            a0 = _mm256_add_epi32(
                a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r1 + 0)), vf1));
            a1 = _mm256_add_epi32(
                a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r1 + 1)), vf1));
            a2 = _mm256_add_epi32(
                a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r1 + 2)), vf1));
            a3 = _mm256_add_epi32(
                a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r1 + 3)), vf1));
            a4 = _mm256_add_epi32(
                a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r1 + 4)), vf1));
            a5 = _mm256_add_epi32(
                a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r1 + 5)), vf1));
            a6 = _mm256_add_epi32(
                a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r1 + 6)), vf1));
            a7 = _mm256_add_epi32(
                a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r1 + 7)), vf1));
        }
        if constexpr (NBlocks >= 3) {
            const int16_t *r2 = r0 + 32;
            a0 = _mm256_add_epi32(
                a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r2 + 0)), vf2));
            a1 = _mm256_add_epi32(
                a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r2 + 1)), vf2));
            a2 = _mm256_add_epi32(
                a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r2 + 2)), vf2));
            a3 = _mm256_add_epi32(
                a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r2 + 3)), vf2));
            a4 = _mm256_add_epi32(
                a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r2 + 4)), vf2));
            a5 = _mm256_add_epi32(
                a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r2 + 5)), vf2));
            a6 = _mm256_add_epi32(
                a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r2 + 6)), vf2));
            a7 = _mm256_add_epi32(
                a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r2 + 7)), vf2));
        }
        if constexpr (NBlocks >= 4) {
            const int16_t *r3 = r0 + 48;
            a0 = _mm256_add_epi32(
                a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r3 + 0)), vf3));
            a1 = _mm256_add_epi32(
                a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r3 + 1)), vf3));
            a2 = _mm256_add_epi32(
                a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r3 + 2)), vf3));
            a3 = _mm256_add_epi32(
                a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r3 + 3)), vf3));
            a4 = _mm256_add_epi32(
                a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r3 + 4)), vf3));
            a5 = _mm256_add_epi32(
                a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r3 + 5)), vf3));
            a6 = _mm256_add_epi32(
                a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r3 + 6)), vf3));
            a7 = _mm256_add_epi32(
                a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(r3 + 7)), vf3));
        }
        if constexpr (SumFits) {
            out03 = hadd4_i32_to_i64_avx2(a0, a1, a2, a3);
            out47 = hadd4_i32_to_i64_avx2(a4, a5, a6, a7);
        } else {
            __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
            __m256i u45 = _mm256_setzero_si256(), u67 = _mm256_setzero_si256();
            madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
            madd_accum4_i64_avx2(a4, a5, a6, a7, u45, u67);
            out03 = madd_extract4_vec_i64_avx2(u01, u23);
            out47 = madd_extract4_vec_i64_avx2(u45, u67);
        }
    }

    template <int NBlocks>
    TAKX_LPC_AVX2_INLINE void lpc_dot4_i16_pair_hoisted_avx2(const int16_t *__restrict r0, __m256i vfa0, __m256i vfb0,
                                                             __m256i vfa1, __m256i vfb1, bool fit_a, bool fit_b,
                                                             __m256i &out_a, __m256i &out_b) noexcept {
        __m256i const x0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 0));
        __m256i const x1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 1));
        __m256i const x2 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 2));
        __m256i const x3 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 3));
        __m256i a0 = _mm256_madd_epi16(x0, vfa0);
        __m256i b0 = _mm256_madd_epi16(x0, vfb0);
        __m256i a1 = _mm256_madd_epi16(x1, vfa0);
        __m256i b1 = _mm256_madd_epi16(x1, vfb0);
        __m256i a2 = _mm256_madd_epi16(x2, vfa0);
        __m256i b2 = _mm256_madd_epi16(x2, vfb0);
        __m256i a3 = _mm256_madd_epi16(x3, vfa0);
        __m256i b3 = _mm256_madd_epi16(x3, vfb0);
        if constexpr (NBlocks >= 2) {
            const int16_t *r1 = r0 + 16;
            __m256i const y0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r1 + 0));
            __m256i const y1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r1 + 1));
            __m256i const y2 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r1 + 2));
            __m256i const y3 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r1 + 3));
            a0 = _mm256_add_epi32(a0, _mm256_madd_epi16(y0, vfa1));
            b0 = _mm256_add_epi32(b0, _mm256_madd_epi16(y0, vfb1));
            a1 = _mm256_add_epi32(a1, _mm256_madd_epi16(y1, vfa1));
            b1 = _mm256_add_epi32(b1, _mm256_madd_epi16(y1, vfb1));
            a2 = _mm256_add_epi32(a2, _mm256_madd_epi16(y2, vfa1));
            b2 = _mm256_add_epi32(b2, _mm256_madd_epi16(y2, vfb1));
            a3 = _mm256_add_epi32(a3, _mm256_madd_epi16(y3, vfa1));
            b3 = _mm256_add_epi32(b3, _mm256_madd_epi16(y3, vfb1));
        }
        if (fit_a) {
            out_a = hadd4_i32_to_i64_avx2(a0, a1, a2, a3);
        } else {
            __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
            madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
            out_a = madd_extract4_vec_i64_avx2(u01, u23);
        }
        if (fit_b) {
            out_b = hadd4_i32_to_i64_avx2(b0, b1, b2, b3);
        } else {
            __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
            madd_accum4_i64_avx2(b0, b1, b2, b3, u01, u23);
            out_b = madd_extract4_vec_i64_avx2(u01, u23);
        }
    }

    template <bool HasClamp, int NBlocks, bool SumFits>
    TAKX_LPC_AVX2_INLINE void lpc_fwd_probe_bits_i16_hoisted_mb_avx2(
        const int64_t *__restrict full_x, int pos, const LpcProbeLayout &lay, int b_start, const PreparedLpcInput &prep,
        int P, const int16_t *fpad, int rshift, __m256i vbias, __m256i vsign, __m256i vsign_sh, __m256i vclo,
        __m256i vchi, __m256i v_2p38, __m256i v_lim_xor, __m256i &vovf, int seg_base, ProbeSegAccum &accum) noexcept {
        __m256i const vf0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + 0));
        __m256i const vf1 =
            (NBlocks >= 2) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + 16)) : _mm256_setzero_si256();
        __m256i const vf2 =
            (NBlocks >= 3) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + 32)) : _mm256_setzero_si256();
        __m256i const vf3 =
            (NBlocks >= 4) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + 48)) : _mm256_setzero_si256();
        int const nb = lay.n_blocks;
        int const blen = lay.block_len;
        for (int b = b_start; b < nb; ++b) {
            int const bpos = pos + lay.offsets[static_cast<size_t>(b)];
            const int16_t *__restrict hist_x16 = prep.x16.data() + static_cast<size_t>(bpos - P - prep.base);
            const int64_t *__restrict raw_x = full_x + bpos;
            __m256i vor = _mm256_setzero_si256();
            __m256i vsum = _mm256_setzero_si256();
            int cur_seg = seg_base >> 7;
            int cur_end = ((cur_seg + 1) << 7) - seg_base;
            for (int i = 0; i + 7 < blen; i += 8) {
                __m256i d03, d47;
                lpc_dot8_i16_hoisted_avx2<NBlocks, SumFits>(hist_x16 + i, vf0, vf1, vf2, vf3, d03, d47);
                __m256i const p03 = _mm256_add_epi64(vbias, d03);
                __m256i const p47 = _mm256_add_epi64(vbias, d47);
                emit_res4_accum_avx2<HasClamp>(p03, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                               vovf, vor, vsum);
                emit_res4_accum_avx2<HasClamp>(p47, raw_x + i + 4, rshift, vsign, vsign_sh, vclo, vchi, v_2p38,
                                               v_lim_xor, vovf, vor, vsum);
                if (i + 8 == cur_end) flush_probe_seg_avx2(accum, cur_seg, cur_end, vor, vsum);
            }
            if (((seg_base + blen) & 127) != 0) {
                accum.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor);
                accum.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum);
            }
            seg_base += blen;
        }
    }

    template <bool HasClamp, int NBlocks, bool HiSumFits, bool LoSumFits>
    TAKX_LPC_AVX2_INLINE void lpc_fwd_probe_bits_split12_hoisted_mb_avx2(
        const int64_t *__restrict full_x, int pos, const LpcProbeLayout &lay, int b_start, const PreparedLpcInput &prep,
        int P, const int16_t *fpad, int rshift, __m256i vbias, __m256i vsign, __m256i vsign_sh, __m256i vclo,
        __m256i vchi, __m256i v_2p38, __m256i v_lim_xor, __m256i &vovf, int seg_base, ProbeSegAccum &accum) noexcept {
        __m256i const vf0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + 0));
        __m256i const vf1 =
            (NBlocks >= 2) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + 16)) : _mm256_setzero_si256();
        __m256i const vf2 =
            (NBlocks >= 3) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + 32)) : _mm256_setzero_si256();
        __m256i const vf3 =
            (NBlocks >= 4) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + 48)) : _mm256_setzero_si256();
        int const nb = lay.n_blocks;
        int const blen = lay.block_len;
        for (int b = b_start; b < nb; ++b) {
            int const bpos = pos + lay.offsets[static_cast<size_t>(b)];
            size_t const off = static_cast<size_t>(bpos - P - prep.base);
            const int16_t *__restrict hist_hi = prep.x16_hi.data() + off;
            const int16_t *__restrict hist_lo = prep.x16_lo.data() + off;
            const int64_t *__restrict raw_x = full_x + bpos;
            __m256i vor = _mm256_setzero_si256();
            __m256i vsum = _mm256_setzero_si256();
            int cur_seg = seg_base >> 7;
            int cur_end = ((cur_seg + 1) << 7) - seg_base;
            for (int i = 0; i + 7 < blen; i += 8) {
                __m256i vh03, vh47, vl03, vl47;
                lpc_dot8_i16_hoisted_avx2<NBlocks, HiSumFits>(hist_hi + i, vf0, vf1, vf2, vf3, vh03, vh47);
                lpc_dot8_i16_hoisted_avx2<NBlocks, LoSumFits>(hist_lo + i, vf0, vf1, vf2, vf3, vl03, vl47);
                __m256i const p03 = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vh03, 12)), vl03);
                __m256i const p47 = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vh47, 12)), vl47);
                emit_res4_accum_avx2<HasClamp>(p03, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                               vovf, vor, vsum);
                emit_res4_accum_avx2<HasClamp>(p47, raw_x + i + 4, rshift, vsign, vsign_sh, vclo, vchi, v_2p38,
                                               v_lim_xor, vovf, vor, vsum);
                if (i + 8 == cur_end) flush_probe_seg_avx2(accum, cur_seg, cur_end, vor, vsum);
            }
            if (((seg_base + blen) & 127) != 0) {
                accum.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor);
                accum.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum);
            }
            seg_base += blen;
        }
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    bool lpc_fwd_probe_bits_i16_mb_avx2(const int64_t *__restrict full_x, int pos, const LpcProbeLayout &lay,
                                        int b_start, const PreparedLpcInput &prep, const ExpandedLpc &lpc, int dshift,
                                        const RangeClamp &clamp, int seg_base, ProbeSegAccum &accum,
                                        int32_t max_ab = 32768) noexcept {
        int const P = lpc.order;
        int const qbits = lpc.qbits;
        bool const use_c_split = lpc.fits_c_split;
        uint16_t const hi_mask = use_c_split ? lpc.c_hi_blk_mask : uint16_t{0u};
        int const n_ovf = use_c_split ? 0 : lpc.n_ovf;
        int const p_pad = (P + 15) & ~15;
        alignas(32) int16_t local_fpad[256];
        LpcLaneChunk local_lane_chunks[16];
        const int16_t *fpad = use_c_split ? lpc.c_lo16.data() : lpc.c_rev16.data();
        const int16_t *chipad = lpc.c_hi16.data();
        const LpcLaneChunk *lchunks =
            (use_c_split && hi_mask != 0u) ? lpc.clo_lane_chunks.data() : lpc.lane_chunks.data();
        int n_lchunks = use_c_split ? lpc.n_clo_lane_chunks : lpc.n_lane_chunks;
        int64_t sum_abs_c16 = use_c_split ? lpc.sum_abs_clo16 : lpc.sum_abs_c16;
        if (n_lchunks <= 0) {
            std::memcpy(local_fpad, fpad, static_cast<size_t>(P) * sizeof(int16_t));
            std::memset(local_fpad + P, 0, static_cast<size_t>(p_pad - P) * sizeof(int16_t));
            n_lchunks = build_lpc_i16_lane_chunks(local_fpad, p_pad, local_lane_chunks);
            sum_abs_c16 = 0;
            for (int j = 0; j < P; ++j) sum_abs_c16 += std::abs(static_cast<int64_t>(local_fpad[j]));
            fpad = local_fpad;
            lchunks = local_lane_chunks;
        }
        bool const sum_fits_i32 = (static_cast<int64_t>(max_ab) * sum_abs_c16 <= 2140000000LL);
        bool const lane_fits_i32 =
            use_c_split && (static_cast<int64_t>(max_ab) * lpc.max_lane_sum_clo16 <= 2140000000LL);
        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        __m256i const vbias = _mm256_set1_epi64x(bias);
        __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
        __m256i const vsign_sh = _mm256_set1_epi64x((rshift > 0) ? (1LL << (63 - rshift)) : 0LL);
        __m256i const vclo = _mm256_set1_epi64x(clamp.lo);
        __m256i const vchi = _mm256_set1_epi64x(clamp.hi);
        __m256i const v_2p38 = _mm256_set1_epi64x(1LL << 38);
        __m256i const v_lim_xor = _mm256_set1_epi64x(static_cast<int64_t>((2ULL << 38) ^ 0x8000000000000000ULL));
        __m256i vovf = _mm256_setzero_si256();

        if (hi_mask == 0u && n_ovf == 0 && (sum_fits_i32 || lane_fits_i32 || n_lchunks == 1) && p_pad <= 64) {
            if (sum_fits_i32) {
                switch (p_pad) {
                case 16:
                    lpc_fwd_probe_bits_i16_hoisted_mb_avx2<HasClamp, 1, true>(
                        full_x, pos, lay, b_start, prep, P, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, seg_base, accum);
                    return _mm256_testz_si256(vovf, vovf) != 0;
                case 32:
                    lpc_fwd_probe_bits_i16_hoisted_mb_avx2<HasClamp, 2, true>(
                        full_x, pos, lay, b_start, prep, P, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, seg_base, accum);
                    return _mm256_testz_si256(vovf, vovf) != 0;
                case 48:
                    lpc_fwd_probe_bits_i16_hoisted_mb_avx2<HasClamp, 3, true>(
                        full_x, pos, lay, b_start, prep, P, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, seg_base, accum);
                    return _mm256_testz_si256(vovf, vovf) != 0;
                case 64:
                    lpc_fwd_probe_bits_i16_hoisted_mb_avx2<HasClamp, 4, true>(
                        full_x, pos, lay, b_start, prep, P, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, seg_base, accum);
                    return _mm256_testz_si256(vovf, vovf) != 0;
                default:
                    break;
                }
            } else {
                switch (p_pad) {
                case 16:
                    lpc_fwd_probe_bits_i16_hoisted_mb_avx2<HasClamp, 1, false>(
                        full_x, pos, lay, b_start, prep, P, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, seg_base, accum);
                    return _mm256_testz_si256(vovf, vovf) != 0;
                case 32:
                    lpc_fwd_probe_bits_i16_hoisted_mb_avx2<HasClamp, 2, false>(
                        full_x, pos, lay, b_start, prep, P, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, seg_base, accum);
                    return _mm256_testz_si256(vovf, vovf) != 0;
                case 48:
                    lpc_fwd_probe_bits_i16_hoisted_mb_avx2<HasClamp, 3, false>(
                        full_x, pos, lay, b_start, prep, P, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, seg_base, accum);
                    return _mm256_testz_si256(vovf, vovf) != 0;
                case 64:
                    lpc_fwd_probe_bits_i16_hoisted_mb_avx2<HasClamp, 4, false>(
                        full_x, pos, lay, b_start, prep, P, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, seg_base, accum);
                    return _mm256_testz_si256(vovf, vovf) != 0;
                default:
                    break;
                }
            }
        }

        int const nb = lay.n_blocks;
        int const blen = lay.block_len;
        bool const hi_sum_fit = (static_cast<int64_t>(max_ab) * lpc.sum_abs_chi16 <= 2140000000LL);
        bool const hi_lane_fit = hi_sum_fit || (static_cast<int64_t>(max_ab) * lpc.max_lane_sum_chi16 <= 2140000000LL);
        for (int b = b_start; b < nb; ++b) {
            int const bpos = pos + lay.offsets[static_cast<size_t>(b)];
            const int16_t *__restrict hist_x16 = prep.x16.data() + static_cast<size_t>(bpos - P - prep.base);
            const int64_t *__restrict raw_x = full_x + bpos;
            __m256i vor = _mm256_setzero_si256();
            __m256i vsum = _mm256_setzero_si256();
            int cur_seg = seg_base >> 7;
            int cur_end = ((cur_seg + 1) << 7) - seg_base;
            for (int i = 0; i + 7 < blen; i += 8) {
                const int16_t *r0 = hist_x16 + i;
                __m256i d03, d47;
                lpc_dot8_i16_avx2(r0, fpad, p_pad, lchunks, n_lchunks, sum_fits_i32, lane_fits_i32, d03, d47);
                __m256i p03 = _mm256_add_epi64(vbias, d03);
                __m256i p47 = _mm256_add_epi64(vbias, d47);
                if (hi_mask != 0u) {
                    __m256i h03, h47;
                    lpc_hi_blk_dot8_i16_avx2(r0, chipad, hi_mask, hi_sum_fit, hi_lane_fit, h03, h47);
                    p03 = _mm256_add_epi64(p03, _mm256_slli_epi64(h03, 15));
                    p47 = _mm256_add_epi64(p47, _mm256_slli_epi64(h47, 15));
                } else if (n_ovf > 0) {
                    for (int u = 0; u < n_ovf; ++u) {
                        int const oi = lpc.ovf_idx[static_cast<size_t>(u)];
                        __m256i const vrem =
                            _mm256_set1_epi64x(static_cast<int64_t>(lpc.ovf_rem[static_cast<size_t>(u)]));
                        const int16_t *rp = r0 + oi;
                        __m256i const x03 =
                            _mm256_cvtepi16_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(rp)));
                        __m256i const x47 =
                            _mm256_cvtepi16_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(rp + 4)));
                        p03 = _mm256_add_epi64(p03, _mm256_mul_epi32(vrem, x03));
                        p47 = _mm256_add_epi64(p47, _mm256_mul_epi32(vrem, x47));
                    }
                }
                emit_res4_accum_avx2<HasClamp>(p03, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                               vovf, vor, vsum);
                emit_res4_accum_avx2<HasClamp>(p47, raw_x + i + 4, rshift, vsign, vsign_sh, vclo, vchi, v_2p38,
                                               v_lim_xor, vovf, vor, vsum);
                if (i + 8 == cur_end) flush_probe_seg_avx2(accum, cur_seg, cur_end, vor, vsum);
            }
            if (((seg_base + blen) & 127) != 0) {
                accum.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor);
                accum.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum);
            }
            seg_base += blen;
        }
        return _mm256_testz_si256(vovf, vovf) != 0;
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    bool lpc_fwd_probe_bits_split12_mb_avx2(const int64_t *__restrict full_x, int pos, const LpcProbeLayout &lay,
                                            int b_start, const PreparedLpcInput &prep, const ExpandedLpc &lpc,
                                            int dshift, const RangeClamp &clamp, int32_t max_hi, int seg_base,
                                            ProbeSegAccum &accum) noexcept {
        int const P = lpc.order;
        int const qbits = lpc.qbits;
        int const p_pad = (P + 15) & ~15;
        uint16_t const hi_mask = lpc.c_hi_blk_mask;
        const int16_t *fpad = lpc.c_lo16.data();
        const int16_t *chipad = lpc.c_hi16.data();
        const LpcLaneChunk *lchunks = lpc.clo_lane_chunks.data();
        int n_lchunks = lpc.n_clo_lane_chunks;
        int64_t sum_abs_clo = lpc.sum_abs_clo16;
        LpcLaneChunk local_chunks[16];
        if (n_lchunks <= 0) {
            n_lchunks = build_lpc_i16_lane_chunks(fpad, p_pad, local_chunks);
            lchunks = local_chunks;
            sum_abs_clo = 0;
            for (int j = 0; j < P; ++j) sum_abs_clo += std::abs(static_cast<int64_t>(fpad[j]));
        }
        bool const hi_fits_i32 = (static_cast<int64_t>(max_hi) * sum_abs_clo <= 2140000000LL);
        bool const hi_lane_fits =
            hi_fits_i32 || (static_cast<int64_t>(max_hi) * lpc.max_lane_sum_clo16 <= 2140000000LL);
        bool const lo_fits_i32 = (2048LL * sum_abs_clo <= 2140000000LL);
        bool const lo_lane_fits = lo_fits_i32 || (2048LL * lpc.max_lane_sum_clo16 <= 2140000000LL);
        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        __m256i const vbias = _mm256_set1_epi64x(bias);
        __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
        __m256i const vsign_sh = _mm256_set1_epi64x((rshift > 0) ? (1LL << (63 - rshift)) : 0LL);
        __m256i const vclo = _mm256_set1_epi64x(clamp.lo);
        __m256i const vchi = _mm256_set1_epi64x(clamp.hi);
        __m256i const v_2p38 = _mm256_set1_epi64x(1LL << 38);
        __m256i const v_lim_xor = _mm256_set1_epi64x(static_cast<int64_t>((2ULL << 38) ^ 0x8000000000000000ULL));
        __m256i vovf = _mm256_setzero_si256();

        if (hi_mask == 0u && (hi_fits_i32 || hi_lane_fits || n_lchunks == 1) &&
            (lo_fits_i32 || lo_lane_fits || n_lchunks == 1) && p_pad <= 64) {
            if (hi_fits_i32 && lo_fits_i32) {
                switch (p_pad) {
                case 16:
                    lpc_fwd_probe_bits_split12_hoisted_mb_avx2<HasClamp, 1, true, true>(
                        full_x, pos, lay, b_start, prep, P, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, seg_base, accum);
                    return _mm256_testz_si256(vovf, vovf) != 0;
                case 32:
                    lpc_fwd_probe_bits_split12_hoisted_mb_avx2<HasClamp, 2, true, true>(
                        full_x, pos, lay, b_start, prep, P, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, seg_base, accum);
                    return _mm256_testz_si256(vovf, vovf) != 0;
                case 48:
                    lpc_fwd_probe_bits_split12_hoisted_mb_avx2<HasClamp, 3, true, true>(
                        full_x, pos, lay, b_start, prep, P, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, seg_base, accum);
                    return _mm256_testz_si256(vovf, vovf) != 0;
                case 64:
                    lpc_fwd_probe_bits_split12_hoisted_mb_avx2<HasClamp, 4, true, true>(
                        full_x, pos, lay, b_start, prep, P, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, seg_base, accum);
                    return _mm256_testz_si256(vovf, vovf) != 0;
                default:
                    break;
                }
            } else if (!hi_fits_i32 && lo_fits_i32) {
                switch (p_pad) {
                case 16:
                    lpc_fwd_probe_bits_split12_hoisted_mb_avx2<HasClamp, 1, false, true>(
                        full_x, pos, lay, b_start, prep, P, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, seg_base, accum);
                    return _mm256_testz_si256(vovf, vovf) != 0;
                case 32:
                    lpc_fwd_probe_bits_split12_hoisted_mb_avx2<HasClamp, 2, false, true>(
                        full_x, pos, lay, b_start, prep, P, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, seg_base, accum);
                    return _mm256_testz_si256(vovf, vovf) != 0;
                case 48:
                    lpc_fwd_probe_bits_split12_hoisted_mb_avx2<HasClamp, 3, false, true>(
                        full_x, pos, lay, b_start, prep, P, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, seg_base, accum);
                    return _mm256_testz_si256(vovf, vovf) != 0;
                case 64:
                    lpc_fwd_probe_bits_split12_hoisted_mb_avx2<HasClamp, 4, false, true>(
                        full_x, pos, lay, b_start, prep, P, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, seg_base, accum);
                    return _mm256_testz_si256(vovf, vovf) != 0;
                default:
                    break;
                }
            }
        }

        int const nb = lay.n_blocks;
        int const blen = lay.block_len;
        for (int b = b_start; b < nb; ++b) {
            int const bpos = pos + lay.offsets[static_cast<size_t>(b)];
            size_t const off = static_cast<size_t>(bpos - P - prep.base);
            const int16_t *__restrict hist_hi = prep.x16_hi.data() + off;
            const int16_t *__restrict hist_lo = prep.x16_lo.data() + off;
            const int64_t *__restrict raw_x = full_x + bpos;
            __m256i vor = _mm256_setzero_si256();
            __m256i vsum = _mm256_setzero_si256();
            int cur_seg = seg_base >> 7;
            int cur_end = ((cur_seg + 1) << 7) - seg_base;
            for (int i = 0; i + 7 < blen; i += 8) {
                const int16_t *rh0 = hist_hi + i;
                const int16_t *rl0 = hist_lo + i;
                __m256i vh03, vh47, vl03, vl47;
                lpc_dot8_i16_avx2(rh0, fpad, p_pad, lchunks, n_lchunks, hi_fits_i32, hi_lane_fits, vh03, vh47);
                lpc_dot8_i16_avx2(rl0, fpad, p_pad, lchunks, n_lchunks, lo_fits_i32, lo_lane_fits, vl03, vl47);
                __m256i p03 = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vh03, 12)), vl03);
                __m256i p47 = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vh47, 12)), vl47);
                if (hi_mask != 0u) {
                    bool const hh_sum_fit = (static_cast<int64_t>(max_hi) * lpc.sum_abs_chi16 <= 2140000000LL);
                    bool const hh_lane_fit =
                        hh_sum_fit || (static_cast<int64_t>(max_hi) * lpc.max_lane_sum_chi16 <= 2140000000LL);
                    bool const hl_sum_fit = (2048LL * lpc.sum_abs_chi16 <= 2140000000LL);
                    bool const hl_lane_fit = hl_sum_fit || (2048LL * lpc.max_lane_sum_chi16 <= 2140000000LL);
                    __m256i hh03, hh47, hl03, hl47;
                    lpc_hi_blk_dot8_i16_avx2(rh0, chipad, hi_mask, hh_sum_fit, hh_lane_fit, hh03, hh47);
                    p03 = _mm256_add_epi64(p03, _mm256_slli_epi64(hh03, 27));
                    p47 = _mm256_add_epi64(p47, _mm256_slli_epi64(hh47, 27));
                    lpc_hi_blk_dot8_i16_avx2(rl0, chipad, hi_mask, hl_sum_fit, hl_lane_fit, hl03, hl47);
                    p03 = _mm256_add_epi64(p03, _mm256_slli_epi64(hl03, 15));
                    p47 = _mm256_add_epi64(p47, _mm256_slli_epi64(hl47, 15));
                }
                emit_res4_accum_avx2<HasClamp>(p03, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                               vovf, vor, vsum);
                emit_res4_accum_avx2<HasClamp>(p47, raw_x + i + 4, rshift, vsign, vsign_sh, vclo, vchi, v_2p38,
                                               v_lim_xor, vovf, vor, vsum);
                if (i + 8 == cur_end) flush_probe_seg_avx2(accum, cur_seg, cur_end, vor, vsum);
            }
            if (((seg_base + blen) & 127) != 0) {
                accum.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor);
                accum.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum);
            }
            seg_base += blen;
        }
        return _mm256_testz_si256(vovf, vovf) != 0;
    }

    template <bool HasClamp, int NBlocks>
    TAKX_LPC_AVX2_INLINE void lpc_fwd_probe_bits_i16_pair_hoisted_mb_avx2(
        const int64_t *__restrict full_x, int pos, const LpcProbeLayout &lay, int b_start, const PreparedLpcInput &prep,
        int P_max, const int16_t *fa, const int16_t *fb, bool fit_a, bool fit_b, int rshift, __m256i vbias,
        __m256i vsign, __m256i vsign_sh, __m256i vclo, __m256i vchi, __m256i v_2p38, __m256i v_lim_xor, __m256i &vovf_a,
        __m256i &vovf_b, int seg_base, ProbeSegAccum &accum_a, ProbeSegAccum &accum_b) noexcept {
        __m256i const vfa0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + 0));
        __m256i const vfb0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + 0));
        __m256i const vfa1 =
            (NBlocks >= 2) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + 16)) : _mm256_setzero_si256();
        __m256i const vfb1 =
            (NBlocks >= 2) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + 16)) : _mm256_setzero_si256();
        int const nb = lay.n_blocks;
        int const blen = lay.block_len;
        for (int b = b_start; b < nb; ++b) {
            int const bpos = pos + lay.offsets[static_cast<size_t>(b)];
            const int16_t *__restrict hist_x16 = prep.x16.data() + static_cast<size_t>(bpos - P_max - prep.base);
            const int64_t *__restrict raw_x = full_x + bpos;
            __m256i vor_a = _mm256_setzero_si256(), vsum_a = _mm256_setzero_si256();
            __m256i vor_b = _mm256_setzero_si256(), vsum_b = _mm256_setzero_si256();
            int cur_seg = seg_base >> 7;
            int cur_end = ((cur_seg + 1) << 7) - seg_base;
            for (int i = 0; i + 3 < blen; i += 4) {
                __m256i da, db;
                lpc_dot4_i16_pair_hoisted_avx2<NBlocks>(hist_x16 + i, vfa0, vfb0, vfa1, vfb1, fit_a, fit_b, da, db);
                __m256i const pa = _mm256_add_epi64(vbias, da);
                __m256i const pb = _mm256_add_epi64(vbias, db);
                emit_res4_accum_avx2<HasClamp>(pa, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                               vovf_a, vor_a, vsum_a);
                emit_res4_accum_avx2<HasClamp>(pb, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                               vovf_b, vor_b, vsum_b);
                if (i + 4 == cur_end) {
                    accum_a.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_a);
                    accum_a.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_a);
                    accum_b.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_b);
                    accum_b.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_b);
                    vor_a = _mm256_setzero_si256();
                    vsum_a = _mm256_setzero_si256();
                    vor_b = _mm256_setzero_si256();
                    vsum_b = _mm256_setzero_si256();
                    ++cur_seg;
                    cur_end += 128;
                }
            }
            if (((seg_base + blen) & 127) != 0) {
                accum_a.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_a);
                accum_a.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_a);
                accum_b.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_b);
                accum_b.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_b);
            }
            seg_base += blen;
        }
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    void lpc_fwd_probe_bits_i16_pair_mb_avx2(const int64_t *__restrict full_x, int pos, const LpcProbeLayout &lay,
                                             int b_start, const PreparedLpcInput &prep, const ExpandedLpc &lpc_a,
                                             const ExpandedLpc &lpc_b, const int16_t *fa, const int16_t *fb, int P_max,
                                             uint16_t hm_a, uint16_t hm_b, bool fit_a, bool fit_b, bool allow_ovf_hi,
                                             int dshift, const RangeClamp &clamp, int32_t max_ab, int seg_base,
                                             ProbeSegAccum &accum_a, ProbeSegAccum &accum_b, bool &ok_a,
                                             bool &ok_b) noexcept {
        int const p_pad = (P_max + 15) & ~15;
        bool const use_split_a = lpc_a.fits_c_split;
        bool const use_split_b = lpc_b.fits_c_split;
        int const rshift = lpc_a.qbits - dshift;
        int64_t const bias = lpc_round_bias(lpc_a.qbits, dshift);
        __m256i const vbias = _mm256_set1_epi64x(bias);
        __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
        __m256i const vsign_sh = _mm256_set1_epi64x((rshift > 0) ? (1LL << (63 - rshift)) : 0LL);
        __m256i const vclo = _mm256_set1_epi64x(clamp.lo);
        __m256i const vchi = _mm256_set1_epi64x(clamp.hi);
        __m256i const v_2p38 = _mm256_set1_epi64x(1LL << 38);
        __m256i const v_lim_xor = _mm256_set1_epi64x(static_cast<int64_t>((2ULL << 38) ^ 0x8000000000000000ULL));
        __m256i vovf_a = _mm256_setzero_si256(), vovf_b = _mm256_setzero_si256();

        bool const no_ovf =
            (hm_a == 0u && hm_b == 0u) && (!allow_ovf_hi || (((!use_split_a && lpc_a.n_ovf == 0) || use_split_a) &&
                                                             ((!use_split_b && lpc_b.n_ovf == 0) || use_split_b)));
        if (no_ovf && (p_pad == 16 || p_pad == 32)) {
            if (p_pad == 16) {
                lpc_fwd_probe_bits_i16_pair_hoisted_mb_avx2<HasClamp, 1>(
                    full_x, pos, lay, b_start, prep, P_max, fa, fb, fit_a, fit_b, rshift, vbias, vsign, vsign_sh, vclo,
                    vchi, v_2p38, v_lim_xor, vovf_a, vovf_b, seg_base, accum_a, accum_b);
            } else {
                lpc_fwd_probe_bits_i16_pair_hoisted_mb_avx2<HasClamp, 2>(
                    full_x, pos, lay, b_start, prep, P_max, fa, fb, fit_a, fit_b, rshift, vbias, vsign, vsign_sh, vclo,
                    vchi, v_2p38, v_lim_xor, vovf_a, vovf_b, seg_base, accum_a, accum_b);
            }
            if (_mm256_testz_si256(vovf_a, vovf_a) == 0) ok_a = false;
            if (_mm256_testz_si256(vovf_b, vovf_b) == 0) ok_b = false;
            return;
        }

        bool const sfa = (static_cast<int64_t>(max_ab) * lpc_a.sum_abs_chi16 <= 2140000000LL);
        bool const lfa = sfa || (static_cast<int64_t>(max_ab) * lpc_a.max_lane_sum_chi16 <= 2140000000LL);
        bool const sfb = (static_cast<int64_t>(max_ab) * lpc_b.sum_abs_chi16 <= 2140000000LL);
        bool const lfb = sfb || (static_cast<int64_t>(max_ab) * lpc_b.max_lane_sum_chi16 <= 2140000000LL);
        int const nb = lay.n_blocks;
        int const blen = lay.block_len;
        for (int b = b_start; b < nb; ++b) {
            int const bpos = pos + lay.offsets[static_cast<size_t>(b)];
            const int16_t *__restrict hist_x16 = prep.x16.data() + static_cast<size_t>(bpos - P_max - prep.base);
            const int64_t *__restrict raw_x = full_x + bpos;
            __m256i vor_a = _mm256_setzero_si256(), vsum_a = _mm256_setzero_si256();
            __m256i vor_b = _mm256_setzero_si256(), vsum_b = _mm256_setzero_si256();
            int cur_seg = seg_base >> 7;
            int cur_end = ((cur_seg + 1) << 7) - seg_base;
            for (int i = 0; i + 3 < blen; i += 4) {
                const int16_t *r0 = hist_x16 + i;
                __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
                __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
                __m256i b0 = _mm256_setzero_si256(), b1 = _mm256_setzero_si256();
                __m256i b2 = _mm256_setzero_si256(), b3 = _mm256_setzero_si256();
                int j = 0;
                for (; j + 31 < p_pad; j += 32) {
                    {
                        __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j));
                        __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j));
                        const int16_t *rj = r0 + j;
                        __m256i const x0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                        __m256i const x1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                        __m256i const x2 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                        __m256i const x3 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                        a0 = _mm256_add_epi32(a0, _mm256_madd_epi16(x0, vfa));
                        b0 = _mm256_add_epi32(b0, _mm256_madd_epi16(x0, vfb));
                        a1 = _mm256_add_epi32(a1, _mm256_madd_epi16(x1, vfa));
                        b1 = _mm256_add_epi32(b1, _mm256_madd_epi16(x1, vfb));
                        a2 = _mm256_add_epi32(a2, _mm256_madd_epi16(x2, vfa));
                        b2 = _mm256_add_epi32(b2, _mm256_madd_epi16(x2, vfb));
                        a3 = _mm256_add_epi32(a3, _mm256_madd_epi16(x3, vfa));
                        b3 = _mm256_add_epi32(b3, _mm256_madd_epi16(x3, vfb));
                    }
                    {
                        __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j + 16));
                        __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j + 16));
                        const int16_t *rj = r0 + j + 16;
                        __m256i const x0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                        __m256i const x1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                        __m256i const x2 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                        __m256i const x3 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                        a0 = _mm256_add_epi32(a0, _mm256_madd_epi16(x0, vfa));
                        b0 = _mm256_add_epi32(b0, _mm256_madd_epi16(x0, vfb));
                        a1 = _mm256_add_epi32(a1, _mm256_madd_epi16(x1, vfa));
                        b1 = _mm256_add_epi32(b1, _mm256_madd_epi16(x1, vfb));
                        a2 = _mm256_add_epi32(a2, _mm256_madd_epi16(x2, vfa));
                        b2 = _mm256_add_epi32(b2, _mm256_madd_epi16(x2, vfb));
                        a3 = _mm256_add_epi32(a3, _mm256_madd_epi16(x3, vfa));
                        b3 = _mm256_add_epi32(b3, _mm256_madd_epi16(x3, vfb));
                    }
                }
                if (j < p_pad) {
                    __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j));
                    __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j));
                    const int16_t *rj = r0 + j;
                    __m256i const x0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                    __m256i const x1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                    __m256i const x2 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                    __m256i const x3 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                    a0 = _mm256_add_epi32(a0, _mm256_madd_epi16(x0, vfa));
                    b0 = _mm256_add_epi32(b0, _mm256_madd_epi16(x0, vfb));
                    a1 = _mm256_add_epi32(a1, _mm256_madd_epi16(x1, vfa));
                    b1 = _mm256_add_epi32(b1, _mm256_madd_epi16(x1, vfb));
                    a2 = _mm256_add_epi32(a2, _mm256_madd_epi16(x2, vfa));
                    b2 = _mm256_add_epi32(b2, _mm256_madd_epi16(x2, vfb));
                    a3 = _mm256_add_epi32(a3, _mm256_madd_epi16(x3, vfa));
                    b3 = _mm256_add_epi32(b3, _mm256_madd_epi16(x3, vfb));
                }
                __m256i pa, pb;
                if (fit_a) {
                    pa = _mm256_add_epi64(vbias, hadd4_i32_to_i64_avx2(a0, a1, a2, a3));
                } else {
                    __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                    madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
                    pa = _mm256_add_epi64(vbias, madd_extract4_vec_i64_avx2(u01, u23));
                }
                if (fit_b) {
                    pb = _mm256_add_epi64(vbias, hadd4_i32_to_i64_avx2(b0, b1, b2, b3));
                } else {
                    __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                    madd_accum4_i64_avx2(b0, b1, b2, b3, u01, u23);
                    pb = _mm256_add_epi64(vbias, madd_extract4_vec_i64_avx2(u01, u23));
                }
                if (allow_ovf_hi) {
                    if (hm_a != 0u && hm_a == hm_b) {
                        __m256i ha, hb;
                        lpc_hi_blk_dot4_pair_i16_avx2(r0, lpc_a.c_hi16.data(), lpc_b.c_hi16.data(), hm_a, sfa, lfa, sfb,
                                                      lfb, ha, hb);
                        pa = _mm256_add_epi64(pa, _mm256_slli_epi64(ha, 15));
                        pb = _mm256_add_epi64(pb, _mm256_slli_epi64(hb, 15));
                    } else {
                        if (hm_a != 0u) {
                            __m256i const h03 = lpc_hi_blk_dot4_i16_avx2(r0, lpc_a.c_hi16.data(), hm_a, sfa, lfa);
                            pa = _mm256_add_epi64(pa, _mm256_slli_epi64(h03, 15));
                        } else if (!use_split_a && lpc_a.n_ovf > 0) {
                            for (int u = 0; u < lpc_a.n_ovf; ++u) {
                                int const oi = lpc_a.ovf_idx[static_cast<size_t>(u)];
                                __m256i const vrem =
                                    _mm256_set1_epi64x(static_cast<int64_t>(lpc_a.ovf_rem[static_cast<size_t>(u)]));
                                __m256i const x03 =
                                    _mm256_cvtepi16_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(r0 + oi)));
                                pa = _mm256_add_epi64(pa, _mm256_mul_epi32(vrem, x03));
                            }
                        }
                        if (hm_b != 0u) {
                            __m256i const h03 = lpc_hi_blk_dot4_i16_avx2(r0, lpc_b.c_hi16.data(), hm_b, sfb, lfb);
                            pb = _mm256_add_epi64(pb, _mm256_slli_epi64(h03, 15));
                        } else if (!use_split_b && lpc_b.n_ovf > 0) {
                            for (int u = 0; u < lpc_b.n_ovf; ++u) {
                                int const oi = lpc_b.ovf_idx[static_cast<size_t>(u)];
                                __m256i const vrem =
                                    _mm256_set1_epi64x(static_cast<int64_t>(lpc_b.ovf_rem[static_cast<size_t>(u)]));
                                __m256i const x03 =
                                    _mm256_cvtepi16_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(r0 + oi)));
                                pb = _mm256_add_epi64(pb, _mm256_mul_epi32(vrem, x03));
                            }
                        }
                    }
                }
                emit_res4_accum_avx2<HasClamp>(pa, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                               vovf_a, vor_a, vsum_a);
                emit_res4_accum_avx2<HasClamp>(pb, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                               vovf_b, vor_b, vsum_b);
                if (i + 4 == cur_end) {
                    accum_a.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_a);
                    accum_a.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_a);
                    accum_b.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_b);
                    accum_b.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_b);
                    vor_a = _mm256_setzero_si256();
                    vsum_a = _mm256_setzero_si256();
                    vor_b = _mm256_setzero_si256();
                    vsum_b = _mm256_setzero_si256();
                    ++cur_seg;
                    cur_end += 128;
                }
            }
            if (((seg_base + blen) & 127) != 0) {
                accum_a.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_a);
                accum_a.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_a);
                accum_b.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_b);
                accum_b.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_b);
            }
            seg_base += blen;
        }
        if (_mm256_testz_si256(vovf_a, vovf_a) == 0) ok_a = false;
        if (_mm256_testz_si256(vovf_b, vovf_b) == 0) ok_b = false;
    }

    template <bool HasClamp, int NBlocks>
    TAKX_LPC_AVX2_INLINE void lpc_fwd_probe_bits_split12_pair_hoisted_mb_avx2(
        const int64_t *__restrict full_x, int pos, const LpcProbeLayout &lay, int b_start, const PreparedLpcInput &prep,
        int P_max, const int16_t *fa, const int16_t *fb, bool hi_fit_a, bool hi_fit_b, bool lo_fit_a, bool lo_fit_b,
        int rshift, __m256i vbias, __m256i vsign, __m256i vsign_sh, __m256i vclo, __m256i vchi, __m256i v_2p38,
        __m256i v_lim_xor, __m256i &vovf_a, __m256i &vovf_b, int seg_base, ProbeSegAccum &accum_a,
        ProbeSegAccum &accum_b) noexcept {
        __m256i const vfa0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + 0));
        __m256i const vfb0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + 0));
        __m256i const vfa1 =
            (NBlocks >= 2) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + 16)) : _mm256_setzero_si256();
        __m256i const vfb1 =
            (NBlocks >= 2) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + 16)) : _mm256_setzero_si256();
        int const nb = lay.n_blocks;
        int const blen = lay.block_len;
        for (int b = b_start; b < nb; ++b) {
            int const bpos = pos + lay.offsets[static_cast<size_t>(b)];
            size_t const off = static_cast<size_t>(bpos - P_max - prep.base);
            const int16_t *__restrict hist_hi = prep.x16_hi.data() + off;
            const int16_t *__restrict hist_lo = prep.x16_lo.data() + off;
            const int64_t *__restrict raw_x = full_x + bpos;
            __m256i vor_a = _mm256_setzero_si256(), vsum_a = _mm256_setzero_si256();
            __m256i vor_b = _mm256_setzero_si256(), vsum_b = _mm256_setzero_si256();
            int cur_seg = seg_base >> 7;
            int cur_end = ((cur_seg + 1) << 7) - seg_base;
            for (int i = 0; i + 3 < blen; i += 4) {
                __m256i vha, vhb, vla, vlb;
                lpc_dot4_i16_pair_hoisted_avx2<NBlocks>(hist_hi + i, vfa0, vfb0, vfa1, vfb1, hi_fit_a, hi_fit_b, vha,
                                                        vhb);
                lpc_dot4_i16_pair_hoisted_avx2<NBlocks>(hist_lo + i, vfa0, vfb0, vfa1, vfb1, lo_fit_a, lo_fit_b, vla,
                                                        vlb);
                __m256i const pa = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vha, 12)), vla);
                __m256i const pb = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vhb, 12)), vlb);
                emit_res4_accum_avx2<HasClamp>(pa, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                               vovf_a, vor_a, vsum_a);
                emit_res4_accum_avx2<HasClamp>(pb, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                               vovf_b, vor_b, vsum_b);
                if (i + 4 == cur_end) {
                    accum_a.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_a);
                    accum_a.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_a);
                    accum_b.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_b);
                    accum_b.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_b);
                    vor_a = _mm256_setzero_si256();
                    vsum_a = _mm256_setzero_si256();
                    vor_b = _mm256_setzero_si256();
                    vsum_b = _mm256_setzero_si256();
                    ++cur_seg;
                    cur_end += 128;
                }
            }
            if (((seg_base + blen) & 127) != 0) {
                accum_a.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_a);
                accum_a.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_a);
                accum_b.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_b);
                accum_b.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_b);
            }
            seg_base += blen;
        }
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    void lpc_fwd_probe_bits_split12_pair_mb_avx2(const int64_t *__restrict full_x, int pos, const LpcProbeLayout &lay,
                                                 int b_start, const PreparedLpcInput &prep, const ExpandedLpc &lpc_a,
                                                 const ExpandedLpc &lpc_b, const int16_t *fa, const int16_t *fb,
                                                 int P_max, uint16_t hm_a, uint16_t hm_b, bool hi_fit_a, bool hi_fit_b,
                                                 bool lo_fit_a, bool lo_fit_b, int dshift, const RangeClamp &clamp,
                                                 int32_t max_hi, int seg_base, ProbeSegAccum &accum_a,
                                                 ProbeSegAccum &accum_b, bool &ok_a, bool &ok_b) noexcept {
        int const p_pad = (P_max + 15) & ~15;
        int const rshift = lpc_a.qbits - dshift;
        int64_t const bias = lpc_round_bias(lpc_a.qbits, dshift);
        __m256i const vbias = _mm256_set1_epi64x(bias);
        __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
        __m256i const vsign_sh = _mm256_set1_epi64x((rshift > 0) ? (1LL << (63 - rshift)) : 0LL);
        __m256i const vclo = _mm256_set1_epi64x(clamp.lo);
        __m256i const vchi = _mm256_set1_epi64x(clamp.hi);
        __m256i const v_2p38 = _mm256_set1_epi64x(1LL << 38);
        __m256i const v_lim_xor = _mm256_set1_epi64x(static_cast<int64_t>((2ULL << 38) ^ 0x8000000000000000ULL));
        __m256i vovf_a = _mm256_setzero_si256(), vovf_b = _mm256_setzero_si256();

        if (hm_a == 0u && hm_b == 0u && (p_pad == 16 || p_pad == 32)) {
            if (p_pad == 16) {
                lpc_fwd_probe_bits_split12_pair_hoisted_mb_avx2<HasClamp, 1>(
                    full_x, pos, lay, b_start, prep, P_max, fa, fb, hi_fit_a, hi_fit_b, lo_fit_a, lo_fit_b, rshift,
                    vbias, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor, vovf_a, vovf_b, seg_base, accum_a, accum_b);
            } else {
                lpc_fwd_probe_bits_split12_pair_hoisted_mb_avx2<HasClamp, 2>(
                    full_x, pos, lay, b_start, prep, P_max, fa, fb, hi_fit_a, hi_fit_b, lo_fit_a, lo_fit_b, rshift,
                    vbias, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor, vovf_a, vovf_b, seg_base, accum_a, accum_b);
            }
            if (_mm256_testz_si256(vovf_a, vovf_a) == 0) ok_a = false;
            if (_mm256_testz_si256(vovf_b, vovf_b) == 0) ok_b = false;
            return;
        }

        int const nb = lay.n_blocks;
        int const blen = lay.block_len;
        for (int b = b_start; b < nb; ++b) {
            int const bpos = pos + lay.offsets[static_cast<size_t>(b)];
            size_t const off = static_cast<size_t>(bpos - P_max - prep.base);
            const int16_t *__restrict hist_hi = prep.x16_hi.data() + off;
            const int16_t *__restrict hist_lo = prep.x16_lo.data() + off;
            const int64_t *__restrict raw_x = full_x + bpos;
            __m256i vor_a = _mm256_setzero_si256(), vsum_a = _mm256_setzero_si256();
            __m256i vor_b = _mm256_setzero_si256(), vsum_b = _mm256_setzero_si256();
            bool const hhsfa = (static_cast<int64_t>(max_hi) * lpc_a.sum_abs_chi16 <= 2140000000LL);
            bool const hhlfa = hhsfa || (static_cast<int64_t>(max_hi) * lpc_a.max_lane_sum_chi16 <= 2140000000LL);
            bool const hhsfb = (static_cast<int64_t>(max_hi) * lpc_b.sum_abs_chi16 <= 2140000000LL);
            bool const hhlfb = hhsfb || (static_cast<int64_t>(max_hi) * lpc_b.max_lane_sum_chi16 <= 2140000000LL);
            bool const hlsfa = (2048LL * lpc_a.sum_abs_chi16 <= 2140000000LL);
            bool const hllfa = hlsfa || (2048LL * lpc_a.max_lane_sum_chi16 <= 2140000000LL);
            bool const hlsfb = (2048LL * lpc_b.sum_abs_chi16 <= 2140000000LL);
            bool const hllfb = hlsfb || (2048LL * lpc_b.max_lane_sum_chi16 <= 2140000000LL);
            int cur_seg = seg_base >> 7;
            int cur_end = ((cur_seg + 1) << 7) - seg_base;
            for (int i = 0; i + 3 < blen; i += 4) {
                const int16_t *rh0 = hist_hi + i;
                const int16_t *rl0 = hist_lo + i;
                __m256i ah0 = _mm256_setzero_si256(), ah1 = _mm256_setzero_si256();
                __m256i ah2 = _mm256_setzero_si256(), ah3 = _mm256_setzero_si256();
                __m256i bh0 = _mm256_setzero_si256(), bh1 = _mm256_setzero_si256();
                __m256i bh2 = _mm256_setzero_si256(), bh3 = _mm256_setzero_si256();
                int j = 0;
                for (; j + 31 < p_pad; j += 32) {
                    {
                        __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j));
                        __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j));
                        const int16_t *rj = rh0 + j;
                        __m256i const x0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                        __m256i const x1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                        __m256i const x2 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                        __m256i const x3 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                        ah0 = _mm256_add_epi32(ah0, _mm256_madd_epi16(x0, vfa));
                        bh0 = _mm256_add_epi32(bh0, _mm256_madd_epi16(x0, vfb));
                        ah1 = _mm256_add_epi32(ah1, _mm256_madd_epi16(x1, vfa));
                        bh1 = _mm256_add_epi32(bh1, _mm256_madd_epi16(x1, vfb));
                        ah2 = _mm256_add_epi32(ah2, _mm256_madd_epi16(x2, vfa));
                        bh2 = _mm256_add_epi32(bh2, _mm256_madd_epi16(x2, vfb));
                        ah3 = _mm256_add_epi32(ah3, _mm256_madd_epi16(x3, vfa));
                        bh3 = _mm256_add_epi32(bh3, _mm256_madd_epi16(x3, vfb));
                    }
                    {
                        __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j + 16));
                        __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j + 16));
                        const int16_t *rj = rh0 + j + 16;
                        __m256i const x0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                        __m256i const x1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                        __m256i const x2 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                        __m256i const x3 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                        ah0 = _mm256_add_epi32(ah0, _mm256_madd_epi16(x0, vfa));
                        bh0 = _mm256_add_epi32(bh0, _mm256_madd_epi16(x0, vfb));
                        ah1 = _mm256_add_epi32(ah1, _mm256_madd_epi16(x1, vfa));
                        bh1 = _mm256_add_epi32(bh1, _mm256_madd_epi16(x1, vfb));
                        ah2 = _mm256_add_epi32(ah2, _mm256_madd_epi16(x2, vfa));
                        bh2 = _mm256_add_epi32(bh2, _mm256_madd_epi16(x2, vfb));
                        ah3 = _mm256_add_epi32(ah3, _mm256_madd_epi16(x3, vfa));
                        bh3 = _mm256_add_epi32(bh3, _mm256_madd_epi16(x3, vfb));
                    }
                }
                if (j < p_pad) {
                    __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j));
                    __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j));
                    const int16_t *rj = rh0 + j;
                    __m256i const x0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                    __m256i const x1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                    __m256i const x2 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                    __m256i const x3 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                    ah0 = _mm256_add_epi32(ah0, _mm256_madd_epi16(x0, vfa));
                    bh0 = _mm256_add_epi32(bh0, _mm256_madd_epi16(x0, vfb));
                    ah1 = _mm256_add_epi32(ah1, _mm256_madd_epi16(x1, vfa));
                    bh1 = _mm256_add_epi32(bh1, _mm256_madd_epi16(x1, vfb));
                    ah2 = _mm256_add_epi32(ah2, _mm256_madd_epi16(x2, vfa));
                    bh2 = _mm256_add_epi32(bh2, _mm256_madd_epi16(x2, vfb));
                    ah3 = _mm256_add_epi32(ah3, _mm256_madd_epi16(x3, vfa));
                    bh3 = _mm256_add_epi32(bh3, _mm256_madd_epi16(x3, vfb));
                }
                __m256i vha, vhb;
                if (hi_fit_a) {
                    vha = hadd4_i32_to_i64_avx2(ah0, ah1, ah2, ah3);
                } else {
                    __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                    madd_accum4_i64_avx2(ah0, ah1, ah2, ah3, u01, u23);
                    vha = madd_extract4_vec_i64_avx2(u01, u23);
                }
                if (hi_fit_b) {
                    vhb = hadd4_i32_to_i64_avx2(bh0, bh1, bh2, bh3);
                } else {
                    __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                    madd_accum4_i64_avx2(bh0, bh1, bh2, bh3, u01, u23);
                    vhb = madd_extract4_vec_i64_avx2(u01, u23);
                }

                __m256i al0 = _mm256_setzero_si256(), al1 = _mm256_setzero_si256();
                __m256i al2 = _mm256_setzero_si256(), al3 = _mm256_setzero_si256();
                __m256i bl0 = _mm256_setzero_si256(), bl1 = _mm256_setzero_si256();
                __m256i bl2 = _mm256_setzero_si256(), bl3 = _mm256_setzero_si256();
                j = 0;
                for (; j + 31 < p_pad; j += 32) {
                    {
                        __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j));
                        __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j));
                        const int16_t *rj = rl0 + j;
                        __m256i const x0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                        __m256i const x1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                        __m256i const x2 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                        __m256i const x3 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                        al0 = _mm256_add_epi32(al0, _mm256_madd_epi16(x0, vfa));
                        bl0 = _mm256_add_epi32(bl0, _mm256_madd_epi16(x0, vfb));
                        al1 = _mm256_add_epi32(al1, _mm256_madd_epi16(x1, vfa));
                        bl1 = _mm256_add_epi32(bl1, _mm256_madd_epi16(x1, vfb));
                        al2 = _mm256_add_epi32(al2, _mm256_madd_epi16(x2, vfa));
                        bl2 = _mm256_add_epi32(bl2, _mm256_madd_epi16(x2, vfb));
                        al3 = _mm256_add_epi32(al3, _mm256_madd_epi16(x3, vfa));
                        bl3 = _mm256_add_epi32(bl3, _mm256_madd_epi16(x3, vfb));
                    }
                    {
                        __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j + 16));
                        __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j + 16));
                        const int16_t *rj = rl0 + j + 16;
                        __m256i const x0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                        __m256i const x1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                        __m256i const x2 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                        __m256i const x3 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                        al0 = _mm256_add_epi32(al0, _mm256_madd_epi16(x0, vfa));
                        bl0 = _mm256_add_epi32(bl0, _mm256_madd_epi16(x0, vfb));
                        al1 = _mm256_add_epi32(al1, _mm256_madd_epi16(x1, vfa));
                        bl1 = _mm256_add_epi32(bl1, _mm256_madd_epi16(x1, vfb));
                        al2 = _mm256_add_epi32(al2, _mm256_madd_epi16(x2, vfa));
                        bl2 = _mm256_add_epi32(bl2, _mm256_madd_epi16(x2, vfb));
                        al3 = _mm256_add_epi32(al3, _mm256_madd_epi16(x3, vfa));
                        bl3 = _mm256_add_epi32(bl3, _mm256_madd_epi16(x3, vfb));
                    }
                }
                if (j < p_pad) {
                    __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j));
                    __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j));
                    const int16_t *rj = rl0 + j;
                    __m256i const x0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                    __m256i const x1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                    __m256i const x2 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                    __m256i const x3 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                    al0 = _mm256_add_epi32(al0, _mm256_madd_epi16(x0, vfa));
                    bl0 = _mm256_add_epi32(bl0, _mm256_madd_epi16(x0, vfb));
                    al1 = _mm256_add_epi32(al1, _mm256_madd_epi16(x1, vfa));
                    bl1 = _mm256_add_epi32(bl1, _mm256_madd_epi16(x1, vfb));
                    al2 = _mm256_add_epi32(al2, _mm256_madd_epi16(x2, vfa));
                    bl2 = _mm256_add_epi32(bl2, _mm256_madd_epi16(x2, vfb));
                    al3 = _mm256_add_epi32(al3, _mm256_madd_epi16(x3, vfa));
                    bl3 = _mm256_add_epi32(bl3, _mm256_madd_epi16(x3, vfb));
                }
                __m256i vla, vlb;
                if (lo_fit_a) {
                    vla = hadd4_i32_to_i64_avx2(al0, al1, al2, al3);
                } else {
                    __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                    madd_accum4_i64_avx2(al0, al1, al2, al3, u01, u23);
                    vla = madd_extract4_vec_i64_avx2(u01, u23);
                }
                if (lo_fit_b) {
                    vlb = hadd4_i32_to_i64_avx2(bl0, bl1, bl2, bl3);
                } else {
                    __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                    madd_accum4_i64_avx2(bl0, bl1, bl2, bl3, u01, u23);
                    vlb = madd_extract4_vec_i64_avx2(u01, u23);
                }

                __m256i pa = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vha, 12)), vla);
                __m256i pb = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vhb, 12)), vlb);
                if (hm_a != 0u && hm_a == hm_b) {
                    __m256i hha, hhb, hla, hlb;
                    lpc_hi_blk_dot4_pair_i16_avx2(rh0, lpc_a.c_hi16.data(), lpc_b.c_hi16.data(), hm_a, hhsfa, hhlfa,
                                                  hhsfb, hhlfb, hha, hhb);
                    lpc_hi_blk_dot4_pair_i16_avx2(rl0, lpc_a.c_hi16.data(), lpc_b.c_hi16.data(), hm_a, hlsfa, hllfa,
                                                  hlsfb, hllfb, hla, hlb);
                    pa = _mm256_add_epi64(pa, _mm256_add_epi64(_mm256_slli_epi64(hha, 27), _mm256_slli_epi64(hla, 15)));
                    pb = _mm256_add_epi64(pb, _mm256_add_epi64(_mm256_slli_epi64(hhb, 27), _mm256_slli_epi64(hlb, 15)));
                } else {
                    if (hm_a != 0u) {
                        __m256i const hh03 = lpc_hi_blk_dot4_i16_avx2(rh0, lpc_a.c_hi16.data(), hm_a, hhsfa, hhlfa);
                        pa = _mm256_add_epi64(pa, _mm256_slli_epi64(hh03, 27));
                        __m256i const hl03 = lpc_hi_blk_dot4_i16_avx2(rl0, lpc_a.c_hi16.data(), hm_a, hlsfa, hllfa);
                        pa = _mm256_add_epi64(pa, _mm256_slli_epi64(hl03, 15));
                    }
                    if (hm_b != 0u) {
                        __m256i const hh03 = lpc_hi_blk_dot4_i16_avx2(rh0, lpc_b.c_hi16.data(), hm_b, hhsfb, hhlfb);
                        pb = _mm256_add_epi64(pb, _mm256_slli_epi64(hh03, 27));
                        __m256i const hl03 = lpc_hi_blk_dot4_i16_avx2(rl0, lpc_b.c_hi16.data(), hm_b, hlsfb, hllfb);
                        pb = _mm256_add_epi64(pb, _mm256_slli_epi64(hl03, 15));
                    }
                }
                emit_res4_accum_avx2<HasClamp>(pa, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                               vovf_a, vor_a, vsum_a);
                emit_res4_accum_avx2<HasClamp>(pb, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                               vovf_b, vor_b, vsum_b);
                if (i + 4 == cur_end) {
                    accum_a.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_a);
                    accum_a.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_a);
                    accum_b.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_b);
                    accum_b.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_b);
                    vor_a = _mm256_setzero_si256();
                    vsum_a = _mm256_setzero_si256();
                    vor_b = _mm256_setzero_si256();
                    vsum_b = _mm256_setzero_si256();
                    ++cur_seg;
                    cur_end += 128;
                }
            }
            if (((seg_base + blen) & 127) != 0) {
                accum_a.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_a);
                accum_a.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_a);
                accum_b.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_b);
                accum_b.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_b);
            }
            seg_base += blen;
        }
        if (_mm256_testz_si256(vovf_a, vovf_a) == 0) ok_a = false;
        if (_mm256_testz_si256(vovf_b, vovf_b) == 0) ok_b = false;
    }

    inline void accum_probe_block_scalar(const int64_t *res, int count, int seg_base, ProbeSegAccum &accum) noexcept {
        int cur_seg = seg_base >> 7;
        int cur_end = ((cur_seg + 1) << 7) - seg_base;
        uint64_t s_or = 0ULL;
        uint64_t s_sum = 0ULL;
        for (int i = 0; i < count; ++i) {
            int64_t const v = res[i];
            uint64_t const av = static_cast<uint64_t>(v < 0 ? -v : v);
            s_or |= av;
            s_sum += av;
            if (i + 1 == cur_end) {
                accum.seg_or[cur_seg] |= s_or;
                accum.seg_sum[cur_seg] += s_sum;
                s_or = 0ULL;
                s_sum = 0ULL;
                ++cur_seg;
                cur_end += 128;
            }
        }
        if (((seg_base + count) & 127) != 0) {
            accum.seg_or[cur_seg] |= s_or;
            accum.seg_sum[cur_seg] += s_sum;
        }
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    bool lpc_fwd_probe_bits_split15_avx2(const int16_t *__restrict hist_hi, const int16_t *__restrict hist_lo,
                                         const int32_t *__restrict hist_x32, const int64_t *__restrict raw_x, int count,
                                         const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp, int32_t max_hi,
                                         int seg_base, ProbeSegAccum &accum) noexcept {
        int const P = lpc.order;
        int const qbits = lpc.qbits;
        int const n_ovf = lpc.n_ovf;
        int const p_pad = (P + 15) & ~15;
        alignas(32) int16_t local_fpad[256];
        LpcLaneChunk local_lane_chunks[16];
        const int16_t *fpad = lpc.c_rev16.data();
        const LpcLaneChunk *lchunks = lpc.lane_chunks.data();
        int n_lchunks = lpc.n_lane_chunks;
        int64_t sum_abs_c16 = lpc.sum_abs_c16;
        int64_t max_pos_neg_c16 = lpc.max_pos_neg_c16;
        if (n_lchunks <= 0) {
            std::memcpy(local_fpad, lpc.c_rev16.data(), static_cast<size_t>(P) * sizeof(int16_t));
            std::memset(local_fpad + P, 0, static_cast<size_t>(p_pad - P) * sizeof(int16_t));
            n_lchunks = build_lpc_i16_lane_chunks(local_fpad, p_pad, local_lane_chunks);
            sum_abs_c16 = 0;
            int64_t sp = 0, sn = 0;
            for (int j = 0; j < P; ++j) {
                int64_t const c = static_cast<int64_t>(local_fpad[j]);
                sum_abs_c16 += (c < 0) ? -c : c;
                if (c > 0)
                    sp += c;
                else if (c < 0)
                    sn -= c;
            }
            max_pos_neg_c16 = std::max(sp, sn);
            fpad = local_fpad;
            lchunks = local_lane_chunks;
        }
        bool const hi_fits_i32 = (static_cast<int64_t>(max_hi) * sum_abs_c16 <= 2140000000LL);
        bool const lo_fits_i32 = (max_pos_neg_c16 <= 65535LL);
        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        __m256i const vbias = _mm256_set1_epi64x(bias);
        __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
        __m256i const vsign_sh = _mm256_set1_epi64x((rshift > 0) ? (1LL << (63 - rshift)) : 0LL);
        __m256i const vclo = _mm256_set1_epi64x(clamp.lo);
        __m256i const vchi = _mm256_set1_epi64x(clamp.hi);
        __m256i const v_2p38 = _mm256_set1_epi64x(1LL << 38);
        __m256i const v_lim_xor = _mm256_set1_epi64x(static_cast<int64_t>((2ULL << 38) ^ 0x8000000000000000ULL));
        __m256i vovf = _mm256_setzero_si256();
        __m256i vor = _mm256_setzero_si256();
        __m256i vsum = _mm256_setzero_si256();
        int cur_seg = seg_base >> 7;
        int cur_end = ((cur_seg + 1) << 7) - seg_base;

        for (int i = 0; i + 7 < count; i += 8) {
            const int16_t *rh0 = hist_hi + i;
            const int16_t *rl0 = hist_lo + i;
            __m256i vh03, vh47, vl03, vl47;
            if (hi_fits_i32) {
                __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
                __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
                __m256i a4 = _mm256_setzero_si256(), a5 = _mm256_setzero_si256();
                __m256i a6 = _mm256_setzero_si256(), a7 = _mm256_setzero_si256();
                for (int j = 0; j < p_pad; j += 16) {
                    __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                    const int16_t *rj = rh0 + j;
                    a0 = _mm256_add_epi32(
                        a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf));
                    a1 = _mm256_add_epi32(
                        a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf));
                    a2 = _mm256_add_epi32(
                        a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf));
                    a3 = _mm256_add_epi32(
                        a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf));
                    a4 = _mm256_add_epi32(
                        a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vf));
                    a5 = _mm256_add_epi32(
                        a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vf));
                    a6 = _mm256_add_epi32(
                        a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vf));
                    a7 = _mm256_add_epi32(
                        a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vf));
                }
                vh03 = hadd4_i32_to_i64_avx2(a0, a1, a2, a3);
                vh47 = hadd4_i32_to_i64_avx2(a4, a5, a6, a7);
            } else {
                __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                __m256i u45 = _mm256_setzero_si256(), u67 = _mm256_setzero_si256();
                for (int c = 0; c < n_lchunks; ++c) {
                    __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
                    __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
                    __m256i a4 = _mm256_setzero_si256(), a5 = _mm256_setzero_si256();
                    __m256i a6 = _mm256_setzero_si256(), a7 = _mm256_setzero_si256();
                    for (int j = lchunks[c].j0; j < lchunks[c].j1; j += 16) {
                        __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                        const int16_t *rj = rh0 + j;
                        a0 = _mm256_add_epi32(
                            a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf));
                        a1 = _mm256_add_epi32(
                            a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf));
                        a2 = _mm256_add_epi32(
                            a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf));
                        a3 = _mm256_add_epi32(
                            a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf));
                        a4 = _mm256_add_epi32(
                            a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vf));
                        a5 = _mm256_add_epi32(
                            a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vf));
                        a6 = _mm256_add_epi32(
                            a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vf));
                        a7 = _mm256_add_epi32(
                            a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vf));
                    }
                    madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
                    madd_accum4_i64_avx2(a4, a5, a6, a7, u45, u67);
                }
                vh03 = madd_extract4_vec_i64_avx2(u01, u23);
                vh47 = madd_extract4_vec_i64_avx2(u45, u67);
            }
            if (lo_fits_i32) {
                __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
                __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
                __m256i a4 = _mm256_setzero_si256(), a5 = _mm256_setzero_si256();
                __m256i a6 = _mm256_setzero_si256(), a7 = _mm256_setzero_si256();
                for (int j = 0; j < p_pad; j += 16) {
                    __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                    const int16_t *rj = rl0 + j;
                    a0 = _mm256_add_epi32(
                        a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf));
                    a1 = _mm256_add_epi32(
                        a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf));
                    a2 = _mm256_add_epi32(
                        a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf));
                    a3 = _mm256_add_epi32(
                        a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf));
                    a4 = _mm256_add_epi32(
                        a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vf));
                    a5 = _mm256_add_epi32(
                        a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vf));
                    a6 = _mm256_add_epi32(
                        a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vf));
                    a7 = _mm256_add_epi32(
                        a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vf));
                }
                vl03 = hadd4_i32_to_i64_avx2(a0, a1, a2, a3);
                vl47 = hadd4_i32_to_i64_avx2(a4, a5, a6, a7);
            } else {
                __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                __m256i u45 = _mm256_setzero_si256(), u67 = _mm256_setzero_si256();
                for (int c = 0; c < n_lchunks; ++c) {
                    __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
                    __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
                    __m256i a4 = _mm256_setzero_si256(), a5 = _mm256_setzero_si256();
                    __m256i a6 = _mm256_setzero_si256(), a7 = _mm256_setzero_si256();
                    for (int j = lchunks[c].j0; j < lchunks[c].j1; j += 16) {
                        __m256i const vf = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + j));
                        const int16_t *rj = rl0 + j;
                        a0 = _mm256_add_epi32(
                            a0, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0)), vf));
                        a1 = _mm256_add_epi32(
                            a1, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1)), vf));
                        a2 = _mm256_add_epi32(
                            a2, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2)), vf));
                        a3 = _mm256_add_epi32(
                            a3, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3)), vf));
                        a4 = _mm256_add_epi32(
                            a4, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 4)), vf));
                        a5 = _mm256_add_epi32(
                            a5, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 5)), vf));
                        a6 = _mm256_add_epi32(
                            a6, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 6)), vf));
                        a7 = _mm256_add_epi32(
                            a7, _mm256_madd_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 7)), vf));
                    }
                    madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
                    madd_accum4_i64_avx2(a4, a5, a6, a7, u45, u67);
                }
                vl03 = madd_extract4_vec_i64_avx2(u01, u23);
                vl47 = madd_extract4_vec_i64_avx2(u45, u67);
            }
            __m256i p03 = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vh03, 15)), vl03);
            __m256i p47 = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vh47, 15)), vl47);
            if (n_ovf > 0) {
                const int32_t *rx0 = hist_x32 + i;
                for (int u = 0; u < n_ovf; ++u) {
                    int const oi = lpc.ovf_idx[static_cast<size_t>(u)];
                    __m256i const vrem = _mm256_set1_epi64x(static_cast<int64_t>(lpc.ovf_rem[static_cast<size_t>(u)]));
                    __m256i const x03 =
                        _mm256_cvtepi32_epi64(_mm_loadu_si128(reinterpret_cast<const __m128i *>(rx0 + oi)));
                    __m256i const x47 =
                        _mm256_cvtepi32_epi64(_mm_loadu_si128(reinterpret_cast<const __m128i *>(rx0 + oi + 4)));
                    p03 = _mm256_add_epi64(p03, _mm256_mul_epi32(vrem, x03));
                    p47 = _mm256_add_epi64(p47, _mm256_mul_epi32(vrem, x47));
                }
            }
            emit_res4_accum_avx2<HasClamp>(p03, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor, vovf,
                                           vor, vsum);
            emit_res4_accum_avx2<HasClamp>(p47, raw_x + i + 4, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                           vovf, vor, vsum);
            if (i + 8 == cur_end) flush_probe_seg_avx2(accum, cur_seg, cur_end, vor, vsum);
        }
        if (((seg_base + count) & 127) != 0) {
            accum.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor);
            accum.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum);
        }
        return _mm256_testz_si256(vovf, vovf) != 0;
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    bool lpc_fwd_probe_bits_i32_mb_avx2(const int64_t *__restrict full_x, int pos, const LpcProbeLayout &lay,
                                        int b_start, const PreparedLpcInput &prep, const ExpandedLpc &lpc, int dshift,
                                        const RangeClamp &clamp, int seg_base, ProbeSegAccum &accum) noexcept {
        int const P = lpc.order;
        const int32_t *__restrict cr = lpc.c_rev32.data();
        int const rshift = lpc.qbits - dshift;
        int64_t const bias = lpc_round_bias(lpc.qbits, dshift);
        __m256i const vbias = _mm256_set1_epi64x(bias);
        __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
        __m256i const vsign_sh = _mm256_set1_epi64x((rshift > 0) ? (1LL << (63 - rshift)) : 0LL);
        __m256i const vclo = _mm256_set1_epi64x(clamp.lo);
        __m256i const vchi = _mm256_set1_epi64x(clamp.hi);
        __m256i const v_2p38 = _mm256_set1_epi64x(1LL << 38);
        __m256i const v_lim_xor = _mm256_set1_epi64x(static_cast<int64_t>((2ULL << 38) ^ 0x8000000000000000ULL));
        __m256i vovf = _mm256_setzero_si256();
        int const nb = lay.n_blocks;
        int const blen = lay.block_len;
        for (int b = b_start; b < nb; ++b) {
            int const bpos = pos + lay.offsets[static_cast<size_t>(b)];
            const int32_t *__restrict hist_x32 = prep.x32.data() + static_cast<size_t>(bpos - P - prep.base);
            const int64_t *__restrict raw_x = full_x + bpos;
            __m256i vor = _mm256_setzero_si256();
            __m256i vsum = _mm256_setzero_si256();
            int cur_seg = seg_base >> 7;
            int cur_end = ((cur_seg + 1) << 7) - seg_base;
            for (int i = 0; i + 15 < blen; i += 16) {
                const int32_t *__restrict r0 = hist_x32 + i;
                __m256i ae0 = vbias, ao0 = vbias;
                __m256i ae1 = vbias, ao1 = vbias;
                if (P > 0) {
                    __m256i w0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 0));
                    __m256i w1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 8));
                    int j = 0;
                    for (; j + 1 < P; j += 2) {
                        __m256i const vc0 = _mm256_set1_epi32(cr[j]);
                        __m256i const vc1 = _mm256_set1_epi32(cr[j + 1]);
                        __m256i const o0 = _mm256_srli_epi64(w0, 32);
                        __m256i const o1 = _mm256_srli_epi64(w1, 32);
                        const int32_t *rjn = r0 + j + 2;
                        __m256i const wn0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rjn + 0));
                        __m256i const wn1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rjn + 8));
                        ae0 = _mm256_add_epi64(ae0,
                                               _mm256_add_epi64(_mm256_mul_epi32(w0, vc0), _mm256_mul_epi32(o0, vc1)));
                        ao0 = _mm256_add_epi64(ao0,
                                               _mm256_add_epi64(_mm256_mul_epi32(o0, vc0), _mm256_mul_epi32(wn0, vc1)));
                        ae1 = _mm256_add_epi64(ae1,
                                               _mm256_add_epi64(_mm256_mul_epi32(w1, vc0), _mm256_mul_epi32(o1, vc1)));
                        ao1 = _mm256_add_epi64(ao1,
                                               _mm256_add_epi64(_mm256_mul_epi32(o1, vc0), _mm256_mul_epi32(wn1, vc1)));
                        w0 = wn0;
                        w1 = wn1;
                    }
                    if (j < P) {
                        __m256i const vc = _mm256_set1_epi32(cr[j]);
                        ae0 = _mm256_add_epi64(ae0, _mm256_mul_epi32(w0, vc));
                        ao0 = _mm256_add_epi64(ao0, _mm256_mul_epi32(_mm256_srli_epi64(w0, 32), vc));
                        ae1 = _mm256_add_epi64(ae1, _mm256_mul_epi32(w1, vc));
                        ao1 = _mm256_add_epi64(ao1, _mm256_mul_epi32(_mm256_srli_epi64(w1, 32), vc));
                    }
                }
                emit_pair8_accum_avx2<HasClamp>(ae0, ao0, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38,
                                                v_lim_xor, vovf, vor, vsum);
                emit_pair8_accum_avx2<HasClamp>(ae1, ao1, raw_x + i + 8, rshift, vsign, vsign_sh, vclo, vchi, v_2p38,
                                                v_lim_xor, vovf, vor, vsum);
                if (i + 16 == cur_end) flush_probe_seg_avx2(accum, cur_seg, cur_end, vor, vsum);
            }
            if (((seg_base + blen) & 127) != 0) {
                accum.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor);
                accum.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum);
            }
            seg_base += blen;
        }
        return _mm256_testz_si256(vovf, vovf) != 0;
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    void lpc_fwd_probe_bits_i32_pair_mb_avx2(const int64_t *__restrict full_x, int pos, const LpcProbeLayout &lay,
                                             int b_start, const PreparedLpcInput &prep, const int32_t *__restrict ca,
                                             const int32_t *__restrict cb, int P_max, int qbits, int dshift,
                                             const RangeClamp &clamp, int seg_base, ProbeSegAccum &accum_a,
                                             ProbeSegAccum &accum_b, bool &ok_a, bool &ok_b) noexcept {
        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        __m256i const vbias = _mm256_set1_epi64x(bias);
        __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
        __m256i const vsign_sh = _mm256_set1_epi64x((rshift > 0) ? (1LL << (63 - rshift)) : 0LL);
        __m256i const vclo = _mm256_set1_epi64x(clamp.lo);
        __m256i const vchi = _mm256_set1_epi64x(clamp.hi);
        __m256i const v_2p38 = _mm256_set1_epi64x(1LL << 38);
        __m256i const v_lim_xor = _mm256_set1_epi64x(static_cast<int64_t>((2ULL << 38) ^ 0x8000000000000000ULL));
        __m256i vovf_a = _mm256_setzero_si256(), vovf_b = _mm256_setzero_si256();
        int const nb = lay.n_blocks;
        int const blen = lay.block_len;
        for (int b = b_start; b < nb; ++b) {
            int const bpos = pos + lay.offsets[static_cast<size_t>(b)];
            const int32_t *__restrict hist_x32 = prep.x32.data() + static_cast<size_t>(bpos - P_max - prep.base);
            const int64_t *__restrict raw_x = full_x + bpos;
            __m256i vor_a = _mm256_setzero_si256(), vsum_a = _mm256_setzero_si256();
            __m256i vor_b = _mm256_setzero_si256(), vsum_b = _mm256_setzero_si256();
            int cur_seg = seg_base >> 7;
            int cur_end = ((cur_seg + 1) << 7) - seg_base;
            for (int i = 0; i + 7 < blen; i += 8) {
                const int32_t *__restrict r0 = hist_x32 + i;
                __m256i ae_a = vbias, ao_a = vbias;
                __m256i ae_b = vbias, ao_b = vbias;
                __m256i w0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0));
                int j = 0;
                for (; j + 1 < P_max; j += 2) {
                    __m256i const o0 = _mm256_srli_epi64(w0, 32);
                    __m256i const wn0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 2));
                    __m256i const vca0 = _mm256_set1_epi32(ca[j]);
                    ae_a = _mm256_add_epi64(ae_a, _mm256_mul_epi32(w0, vca0));
                    ao_a = _mm256_add_epi64(ao_a, _mm256_mul_epi32(o0, vca0));
                    __m256i const vcb0 = _mm256_set1_epi32(cb[j]);
                    ae_b = _mm256_add_epi64(ae_b, _mm256_mul_epi32(w0, vcb0));
                    ao_b = _mm256_add_epi64(ao_b, _mm256_mul_epi32(o0, vcb0));
                    __m256i const vca1 = _mm256_set1_epi32(ca[j + 1]);
                    ae_a = _mm256_add_epi64(ae_a, _mm256_mul_epi32(o0, vca1));
                    ao_a = _mm256_add_epi64(ao_a, _mm256_mul_epi32(wn0, vca1));
                    __m256i const vcb1 = _mm256_set1_epi32(cb[j + 1]);
                    ae_b = _mm256_add_epi64(ae_b, _mm256_mul_epi32(o0, vcb1));
                    ao_b = _mm256_add_epi64(ao_b, _mm256_mul_epi32(wn0, vcb1));
                    w0 = wn0;
                }
                if (j < P_max) {
                    __m256i const o0 = _mm256_srli_epi64(w0, 32);
                    __m256i const vca = _mm256_set1_epi32(ca[j]);
                    ae_a = _mm256_add_epi64(ae_a, _mm256_mul_epi32(w0, vca));
                    ao_a = _mm256_add_epi64(ao_a, _mm256_mul_epi32(o0, vca));
                    __m256i const vcb = _mm256_set1_epi32(cb[j]);
                    ae_b = _mm256_add_epi64(ae_b, _mm256_mul_epi32(w0, vcb));
                    ao_b = _mm256_add_epi64(ao_b, _mm256_mul_epi32(o0, vcb));
                }
                emit_pair8_accum_avx2<HasClamp>(ae_a, ao_a, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38,
                                                v_lim_xor, vovf_a, vor_a, vsum_a);
                emit_pair8_accum_avx2<HasClamp>(ae_b, ao_b, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38,
                                                v_lim_xor, vovf_b, vor_b, vsum_b);
                if (i + 8 == cur_end) {
                    accum_a.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_a);
                    accum_a.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_a);
                    accum_b.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_b);
                    accum_b.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_b);
                    vor_a = _mm256_setzero_si256();
                    vsum_a = _mm256_setzero_si256();
                    vor_b = _mm256_setzero_si256();
                    vsum_b = _mm256_setzero_si256();
                    ++cur_seg;
                    cur_end += 128;
                }
            }
            if (((seg_base + blen) & 127) != 0) {
                accum_a.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_a);
                accum_a.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_a);
                accum_b.seg_or[cur_seg] |= hreduce_or_u64_avx2(vor_b);
                accum_b.seg_sum[cur_seg] += hreduce_sum_u64_avx2(vsum_b);
            }
            seg_base += blen;
        }
        if (_mm256_testz_si256(vovf_a, vovf_a) == 0) ok_a = false;
        if (_mm256_testz_si256(vovf_b, vovf_b) == 0) ok_b = false;
    }

#endif // TAK_X86_SIMD

    namespace {
        bool eval_expanded_lpc_fwd_probe_bits_pre(const int64_t *full_x, int pos, const LpcProbeLayout &lay,
                                                  const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp,
                                                  const PreparedLpcInput *prep, const int64_t *pre_r, int pre_r_len,
                                                  double &bits_out) {
            int const nb = lay.n_blocks;
            if (nb <= 0) {
                bits_out = 0.0;
                return true;
            }
#if TAK_X86_SIMD
            int const blen = lay.block_len;
            int const P = lpc.order;
            if (P > 0 && lpc.sum_abs > 0 && prep != nullptr && prep->dshift == dshift && (blen & 15) == 0 &&
                (blen == 128 || blen == 192 || blen == 256) && lay.total_samples <= ProbeSegAccum::kMaxSegs * 128 &&
                pos + lay.offsets[static_cast<size_t>(nb - 1)] + blen <= prep->end && takx::simd::cpu_supports_avx2()) {
                int const mode =
                    ((lpc.fits_c_split || lpc.fits_i16) && prep->has_i16)
                        ? 1
                        : ((prep->max_ab <= 2147483647LL &&
                            static_cast<uint64_t>(prep->max_ab) <=
                                (uint64_t{1} << 60) / static_cast<uint64_t>(lpc.sum_abs) &&
                            prep->has_split12 && split12_faster_than_i32(lpc))
                               ? 4
                               : ((prep->max_ab <= 2147483647LL &&
                                   static_cast<uint64_t>(prep->max_ab) <=
                                       (uint64_t{1} << 61) / static_cast<uint64_t>(lpc.sum_abs))
                                      ? ((lpc.fits_i16 && prep->has_split15 && P >= 16 && lpc.n_ovf * 3 <= P) ? 2 : 3)
                                      : 0));
                if (mode != 0) {
                    ProbeSegAccum accum{};
                    accum.total_len = lay.total_samples;
                    int32_t const max_ab_i32 = static_cast<int32_t>(std::max<int64_t>(1, prep->max_ab));
                    int64_t blk_tmp[256];
                    auto run_all = [&](auto clamp_tag) {
                        constexpr bool kClamp = decltype(clamp_tag)::value;
                        int seg_base = 0;
                        int b = 0;
                        for (; b < nb; ++b) {
                            int const bpos = pos + lay.offsets[static_cast<size_t>(b)];
                            if (bpos >= P && bpos - P >= prep->base) break;
                            if (b == 0 && bpos == 0 && pre_r != nullptr && pre_r_len > 0) {
                                int const cp = std::min(blen, pre_r_len);
                                std::memcpy(blk_tmp, pre_r, static_cast<size_t>(cp) * sizeof(int64_t));
                                if (cp < blen && !apply_expanded_lpc_fwd_at(full_x, cp, blen - cp, lpc, dshift, clamp,
                                                                            blk_tmp + cp, prep)) {
                                    return false;
                                }
                            } else if (!apply_expanded_lpc_fwd_at(full_x, bpos, blen, lpc, dshift, clamp, blk_tmp,
                                                                  prep)) {
                                return false;
                            }
                            accum_probe_block_scalar(blk_tmp, blen, seg_base, accum);
                            seg_base += blen;
                        }
                        if (b < nb) {
                            if (mode == 1) {
                                if (!lpc_fwd_probe_bits_i16_mb_avx2<kClamp>(full_x, pos, lay, b, *prep, lpc, dshift,
                                                                            clamp, seg_base, accum, max_ab_i32)) {
                                    return false;
                                }
                            } else if (mode == 4) {
                                if (!lpc_fwd_probe_bits_split12_mb_avx2<kClamp>(full_x, pos, lay, b, *prep, lpc, dshift,
                                                                                clamp, prep->max_hi, seg_base, accum)) {
                                    return false;
                                }
                            } else if (mode == 3) {
                                if (!lpc_fwd_probe_bits_i32_mb_avx2<kClamp>(full_x, pos, lay, b, *prep, lpc, dshift,
                                                                            clamp, seg_base, accum)) {
                                    return false;
                                }
                            } else {
                                for (; b < nb; ++b) {
                                    int const bpos = pos + lay.offsets[static_cast<size_t>(b)];
                                    size_t const off = static_cast<size_t>(bpos - P - prep->base);
                                    if (!lpc_fwd_probe_bits_split15_avx2<kClamp>(
                                            prep->x16_hi.data() + off, prep->x16_lo.data() + off,
                                            prep->x32.data() + off, full_x + bpos, blen, lpc, dshift, clamp,
                                            prep->max_hi, seg_base, accum)) {
                                        return false;
                                    }
                                    seg_base += blen;
                                }
                            }
                        }
                        bits_out = accum.finish_bits();
                        return true;
                    };
                    return clamp.active ? run_all(std::true_type{}) : run_all(std::false_type{});
                }
            }
#else
            (void)pre_r;
            (void)pre_r_len;
#endif
            thread_local std::vector<int64_t> tl_probe_buf;
            size_t const need = static_cast<size_t>(lay.total_samples);
            if (tl_probe_buf.size() < need) tl_probe_buf.resize(need);
            if (!apply_expanded_lpc_fwd_probe(full_x, pos, lay, lpc, dshift, clamp, tl_probe_buf.data(), prep)) {
                return false;
            }
            bits_out = rans::estimate_residual_bits(tl_probe_buf.data(), lay.total_samples);
            return true;
        }
    } // namespace

    bool eval_expanded_lpc_fwd_probe_bits(const int64_t *full_x, int pos, const LpcProbeLayout &lay,
                                          const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp,
                                          const PreparedLpcInput *prep, double &bits_out) {
        return eval_expanded_lpc_fwd_probe_bits_pre(full_x, pos, lay, lpc, dshift, clamp, prep, nullptr, 0, bits_out);
    }

    namespace {
        void eval_expanded_lpc_fwd_probe_bits_pair_pre(const int64_t *full_x, int pos, const LpcProbeLayout &lay,
                                                       const ExpandedLpc &lpc_a, const ExpandedLpc &lpc_b, int dshift,
                                                       const RangeClamp &clamp, const PreparedLpcInput *prep,
                                                       const int64_t *pre_r, int pre_r_len, bool &ok_a,
                                                       double &bits_a_out, bool &ok_b, double &bits_b_out) {
            int const nb = lay.n_blocks;
            if (nb <= 0) {
                ok_a = true;
                ok_b = true;
                bits_a_out = 0.0;
                bits_b_out = 0.0;
                return;
            }
#if TAK_X86_SIMD
            int const blen = lay.block_len;
            int const P_a = lpc_a.order;
            int const P_b = lpc_b.order;
            int const P_min = std::min(P_a, P_b);
            int const P_max = std::max(P_a, P_b);
            if (P_a > 0 && P_b > 0 && P_max <= kMaxLpcOrder && lpc_a.qbits == lpc_b.qbits && lpc_a.sum_abs > 0 &&
                lpc_b.sum_abs > 0 && prep != nullptr && prep->dshift == dshift && (blen & 15) == 0 &&
                (blen == 128 || blen == 192 || blen == 256) && lay.total_samples <= ProbeSegAccum::kMaxSegs * 128 &&
                pos + lay.offsets[static_cast<size_t>(nb - 1)] + blen <= prep->end && takx::simd::cpu_supports_avx2()) {
                bool const same_ord = (P_a == P_b);
                bool const same_ppad = (((P_a + 15) & ~15) == ((P_b + 15) & ~15));
                int32_t const max_ab_chk = static_cast<int32_t>(std::max<int64_t>(1, prep->max_ab));
                bool const use_split_a = lpc_a.fits_c_split;
                bool const use_split_b = lpc_b.fits_c_split;
                uint16_t const hm_a = use_split_a ? lpc_a.c_hi_blk_mask : uint16_t{0u};
                uint16_t const hm_b = use_split_b ? lpc_b.c_hi_blk_mask : uint16_t{0u};
                int64_t const sum_a16 = use_split_a ? lpc_a.sum_abs_clo16 : lpc_a.sum_abs_c16;
                int64_t const sum_b16 = use_split_b ? lpc_b.sum_abs_clo16 : lpc_b.sum_abs_c16;
                bool const fit_a16 = (static_cast<int64_t>(max_ab_chk) * sum_a16 <= 2140000000LL);
                bool const fit_b16 = (static_cast<int64_t>(max_ab_chk) * sum_b16 <= 2140000000LL);
                bool const i16_pair_ok =
                    same_ppad && prep->has_i16 && (use_split_a || lpc_a.fits_i16) && (use_split_b || lpc_b.fits_i16) &&
                    (same_ord
                         ? (((use_split_a ? lpc_a.n_clo_lane_chunks : lpc_a.n_lane_chunks) == 1 ||
                             static_cast<int64_t>(max_ab_chk) *
                                     (use_split_a ? lpc_a.max_lane_sum_clo16 : lpc_a.sum_abs_c16) <=
                                 2140000000LL) &&
                            ((use_split_b ? lpc_b.n_clo_lane_chunks : lpc_b.n_lane_chunks) == 1 ||
                             static_cast<int64_t>(max_ab_chk) *
                                     (use_split_b ? lpc_b.max_lane_sum_clo16 : lpc_b.sum_abs_c16) <=
                                 2140000000LL))
                         : (hm_a == 0u && hm_b == 0u && lpc_a.n_ovf == 0 && lpc_b.n_ovf == 0 && fit_a16 && fit_b16));
                bool const hi_fit_a = (static_cast<int64_t>(prep->max_hi) * lpc_a.sum_abs_clo16 <= 2140000000LL);
                bool const hi_fit_b = (static_cast<int64_t>(prep->max_hi) * lpc_b.sum_abs_clo16 <= 2140000000LL);
                bool const lo_fit_a = (2048LL * lpc_a.sum_abs_clo16 <= 2140000000LL);
                bool const lo_fit_b = (2048LL * lpc_b.sum_abs_clo16 <= 2140000000LL);
                bool const s12_pair_ok =
                    same_ppad && !i16_pair_ok && prep->has_split12 && split12_faster_than_i32(lpc_a) &&
                    split12_faster_than_i32(lpc_b) && prep->max_ab <= 2147483647LL &&
                    static_cast<uint64_t>(prep->max_ab) <= (uint64_t{1} << 60) / static_cast<uint64_t>(lpc_a.sum_abs) &&
                    static_cast<uint64_t>(prep->max_ab) <= (uint64_t{1} << 60) / static_cast<uint64_t>(lpc_b.sum_abs) &&
                    (same_ord ? ((lpc_a.n_clo_lane_chunks == 1 ||
                                  (static_cast<int64_t>(prep->max_hi) * lpc_a.max_lane_sum_clo16 <= 2140000000LL &&
                                   2048LL * lpc_a.max_lane_sum_clo16 <= 2140000000LL)) &&
                                 (lpc_b.n_clo_lane_chunks == 1 ||
                                  (static_cast<int64_t>(prep->max_hi) * lpc_b.max_lane_sum_clo16 <= 2140000000LL &&
                                   2048LL * lpc_b.max_lane_sum_clo16 <= 2140000000LL)))
                              : (hm_a == 0u && hm_b == 0u && hi_fit_a && hi_fit_b && lo_fit_a && lo_fit_b));
                bool const i32_pair_ok =
                    !i16_pair_ok && !s12_pair_ok && (4 * P_min >= 3 * P_max) && prep->max_ab <= 2147483647LL &&
                    static_cast<uint64_t>(prep->max_ab) <= (uint64_t{1} << 61) / static_cast<uint64_t>(lpc_a.sum_abs) &&
                    static_cast<uint64_t>(prep->max_ab) <= (uint64_t{1} << 61) / static_cast<uint64_t>(lpc_b.sum_abs);
                if (i16_pair_ok || s12_pair_ok || i32_pair_ok) {
                    alignas(32) int16_t fa16_pad[256];
                    alignas(32) int16_t fb16_pad[256];
                    alignas(32) int32_t ca32_pad[kMaxLpcOrder];
                    alignas(32) int32_t cb32_pad[kMaxLpcOrder];
                    const int16_t *fa16 = nullptr;
                    const int16_t *fb16 = nullptr;
                    const int32_t *ca32 = nullptr;
                    const int32_t *cb32 = nullptr;
                    if (i16_pair_ok || s12_pair_ok) {
                        const int16_t *src_a =
                            (s12_pair_ok || use_split_a) ? lpc_a.c_lo16.data() : lpc_a.c_rev16.data();
                        const int16_t *src_b =
                            (s12_pair_ok || use_split_b) ? lpc_b.c_lo16.data() : lpc_b.c_rev16.data();
                        if (same_ord) {
                            fa16 = src_a;
                            fb16 = src_b;
                        } else {
                            int const p_pad = (P_max + 15) & ~15;
                            int const d_a = P_max - P_a;
                            int const d_b = P_max - P_b;
                            std::memset(fa16_pad, 0, static_cast<size_t>(p_pad) * sizeof(int16_t));
                            std::memset(fb16_pad, 0, static_cast<size_t>(p_pad) * sizeof(int16_t));
                            std::memcpy(fa16_pad + d_a, src_a, static_cast<size_t>(P_a) * sizeof(int16_t));
                            std::memcpy(fb16_pad + d_b, src_b, static_cast<size_t>(P_b) * sizeof(int16_t));
                            fa16 = fa16_pad;
                            fb16 = fb16_pad;
                        }
                    } else {
                        if (same_ord) {
                            ca32 = lpc_a.c_rev32.data();
                            cb32 = lpc_b.c_rev32.data();
                        } else {
                            int const d_a = P_max - P_a;
                            int const d_b = P_max - P_b;
                            std::memset(ca32_pad, 0, static_cast<size_t>(P_max) * sizeof(int32_t));
                            std::memset(cb32_pad, 0, static_cast<size_t>(P_max) * sizeof(int32_t));
                            std::memcpy(ca32_pad + d_a, lpc_a.c_rev32.data(),
                                        static_cast<size_t>(P_a) * sizeof(int32_t));
                            std::memcpy(cb32_pad + d_b, lpc_b.c_rev32.data(),
                                        static_cast<size_t>(P_b) * sizeof(int32_t));
                            ca32 = ca32_pad;
                            cb32 = cb32_pad;
                        }
                    }
                    ProbeSegAccum accum_a{};
                    ProbeSegAccum accum_b{};
                    accum_a.total_len = lay.total_samples;
                    accum_b.total_len = lay.total_samples;
                    ok_a = true;
                    ok_b = true;
                    int64_t blk_tmp[256];
                    int64_t blk_tmp_b[256];
                    auto run_all = [&](auto clamp_tag) {
                        constexpr bool kClamp = decltype(clamp_tag)::value;
                        int seg_base = 0;
                        int b = 0;
                        for (; b < nb; ++b) {
                            int const bpos = pos + lay.offsets[static_cast<size_t>(b)];
                            if (bpos >= P_max && bpos - P_max >= prep->base) break;
                            if (b == 0 && bpos == 0 && pre_r != nullptr && pre_r_len > 0 && ok_a && ok_b) {
                                int const cp = std::min(blen, pre_r_len);
                                std::memcpy(blk_tmp, pre_r, static_cast<size_t>(cp) * sizeof(int64_t));
                                std::memcpy(blk_tmp_b, pre_r, static_cast<size_t>(cp) * sizeof(int64_t));
                                if (cp < blen) {
                                    bool const use_x32 = (prep->base == 0 && prep->max_ab <= 1073741823LL);
                                    int const rshift = lpc_a.qbits - dshift;
                                    int64_t const bias = lpc_round_bias(lpc_a.qbits, dshift);
                                    int k = cp;
                                    if (use_x32) {
                                        for (; k < blen; ++k) {
                                            if (k >= 8 && k < P_a && k < P_b && k < lpc_a.prog_len &&
                                                k < lpc_b.prog_len) {
                                                int64_t sa = 0, sb = 0;
                                                lpc_dot_i32_pair_avx2(lpc_a.prog_rev_row(k), lpc_b.prog_rev_row(k),
                                                                      prep->x32.data(), k, sa, sb);
                                                int64_t pa = (bias + sa) >> rshift;
                                                int64_t pb = (bias + sb) >> rshift;
                                                if constexpr (kClamp) {
                                                    pa = std::clamp(pa, clamp.lo, clamp.hi);
                                                    pb = std::clamp(pb, clamp.lo, clamp.hi);
                                                }
                                                int64_t const ra = full_x[k] - pa;
                                                int64_t const rb = full_x[k] - pb;
                                                if (residual_exceeds_38(ra)) ok_a = false;
                                                if (residual_exceeds_38(rb)) ok_b = false;
                                                if (!ok_a || !ok_b) {
                                                    if (ok_a) blk_tmp[k] = ra;
                                                    if (ok_b) blk_tmp_b[k] = rb;
                                                    ++k;
                                                    break;
                                                }
                                                blk_tmp[k] = ra;
                                                blk_tmp_b[k] = rb;
                                            } else {
                                                break;
                                            }
                                        }
                                    }
                                    if (k < blen) {
                                        if (ok_a && !apply_expanded_lpc_fwd_at(full_x, k, blen - k, lpc_a, dshift,
                                                                               clamp, blk_tmp + k, prep)) {
                                            ok_a = false;
                                        }
                                        if (ok_b && !apply_expanded_lpc_fwd_at(full_x, k, blen - k, lpc_b, dshift,
                                                                               clamp, blk_tmp_b + k, prep)) {
                                            ok_b = false;
                                        }
                                    }
                                }
                                if (ok_a) accum_probe_block_scalar(blk_tmp, blen, seg_base, accum_a);
                                if (ok_b) accum_probe_block_scalar(blk_tmp_b, blen, seg_base, accum_b);
                            } else {
                                if (ok_a) {
                                    if (!apply_expanded_lpc_fwd_at(full_x, bpos, blen, lpc_a, dshift, clamp, blk_tmp,
                                                                   prep)) {
                                        ok_a = false;
                                    } else {
                                        accum_probe_block_scalar(blk_tmp, blen, seg_base, accum_a);
                                    }
                                }
                                if (ok_b) {
                                    if (!apply_expanded_lpc_fwd_at(full_x, bpos, blen, lpc_b, dshift, clamp, blk_tmp,
                                                                   prep)) {
                                        ok_b = false;
                                    } else {
                                        accum_probe_block_scalar(blk_tmp, blen, seg_base, accum_b);
                                    }
                                }
                            }
                            seg_base += blen;
                        }
                        if (b < nb) {
                            if (i16_pair_ok) {
                                lpc_fwd_probe_bits_i16_pair_mb_avx2<kClamp>(
                                    full_x, pos, lay, b, *prep, lpc_a, lpc_b, fa16, fb16, P_max,
                                    same_ord ? hm_a : uint16_t{0u}, same_ord ? hm_b : uint16_t{0u}, fit_a16, fit_b16,
                                    same_ord, dshift, clamp, max_ab_chk, seg_base, accum_a, accum_b, ok_a, ok_b);
                            } else if (s12_pair_ok) {
                                lpc_fwd_probe_bits_split12_pair_mb_avx2<kClamp>(
                                    full_x, pos, lay, b, *prep, lpc_a, lpc_b, fa16, fb16, P_max,
                                    same_ord ? hm_a : uint16_t{0u}, same_ord ? hm_b : uint16_t{0u}, hi_fit_a, hi_fit_b,
                                    lo_fit_a, lo_fit_b, dshift, clamp, prep->max_hi, seg_base, accum_a, accum_b, ok_a,
                                    ok_b);
                            } else {
                                lpc_fwd_probe_bits_i32_pair_mb_avx2<kClamp>(full_x, pos, lay, b, *prep, ca32, cb32,
                                                                            P_max, lpc_a.qbits, dshift, clamp, seg_base,
                                                                            accum_a, accum_b, ok_a, ok_b);
                            }
                        }
                    };
                    if (clamp.active) {
                        run_all(std::true_type{});
                    } else {
                        run_all(std::false_type{});
                    }
                    if (ok_a) bits_a_out = accum_a.finish_bits();
                    if (ok_b) bits_b_out = accum_b.finish_bits();
                    return;
                }
            }
#else
            (void)pre_r;
            (void)pre_r_len;
#endif
            ok_a = eval_expanded_lpc_fwd_probe_bits(full_x, pos, lay, lpc_a, dshift, clamp, prep, bits_a_out);
            ok_b = eval_expanded_lpc_fwd_probe_bits(full_x, pos, lay, lpc_b, dshift, clamp, prep, bits_b_out);
        }
    } // namespace

    void eval_expanded_lpc_fwd_probe_bits_pair(const int64_t *full_x, int pos, const LpcProbeLayout &lay,
                                               const ExpandedLpc &lpc_a, const ExpandedLpc &lpc_b, int dshift,
                                               const RangeClamp &clamp, const PreparedLpcInput *prep, bool &ok_a,
                                               double &bits_a_out, bool &ok_b, double &bits_b_out) {
        eval_expanded_lpc_fwd_probe_bits_pair_pre(full_x, pos, lay, lpc_a, lpc_b, dshift, clamp, prep, nullptr, 0, ok_a,
                                                  bits_a_out, ok_b, bits_b_out);
    }

#if TAK_X86_SIMD
    namespace {
        inline bool eval_lpc_full_scalar_range(const int64_t *full_x, int pos, int k_begin, int k_end,
                                               const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp,
                                               FullBitsAccum &accum, const PreparedLpcInput *prep = nullptr,
                                               const int64_t *pre_r = nullptr, int pre_r_len = 0) noexcept {
            int const P = lpc.order;
            int const rshift = lpc.qbits - dshift;
            int64_t const bias = lpc_round_bias(lpc.qbits, dshift);
            bool const has_clamp = clamp.active;
            const int32_t *cr = lpc.c_rev32.data();
            int k = k_begin;
            if (pos == 0 && pre_r != nullptr && k < pre_r_len) {
                int const pe = std::min(k_end, pre_r_len);
                for (; k < pe; ++k) accum.add_sample(pre_r[k]);
            }
            bool const use_x32_avx2 = (prep != nullptr && prep->dshift == dshift && prep->base == 0 &&
                                       prep->max_ab <= 1073741823LL && takx::simd::cpu_supports_avx2());
            for (; k < k_end; ++k) {
                int const gi = pos + k;
                int64_t r = 0;
                if (gi < P) {
                    if (gi == 0) {
                        r = full_x[0];
                    } else if (gi < lpc.prog_len) {
                        int64_t sum = bias;
                        const int32_t *pr = lpc.prog_rev_row(gi);
                        if (use_x32_avx2 && gi >= 8) {
                            sum += lpc_dot_i32_avx2(pr, prep->x32.data(), gi);
                        } else {
                            for (int j = 0; j < gi; ++j) {
                                sum += static_cast<int64_t>(pr[j]) * (full_x[j] >> dshift);
                            }
                        }
                        int64_t pred = sum >> rshift;
                        if (has_clamp) pred = std::clamp(pred, clamp.lo, clamp.hi);
                        r = full_x[gi] - pred;
                    } else {
                        int64_t pred = full_x[gi - 1];
                        if (has_clamp) pred = std::clamp(pred, clamp.lo, clamp.hi);
                        r = full_x[gi] - pred;
                    }
                } else {
                    int64_t sum = bias;
                    if (use_x32_avx2 && P >= 8 && gi - P >= 0 && gi <= prep->end) {
                        sum += lpc_dot_i32_avx2(cr, prep->x32.data() + (gi - P), P);
                    } else {
                        const int64_t *xp = full_x + (gi - P);
                        for (int j = 0; j < P; ++j) {
                            sum += static_cast<int64_t>(cr[j]) * (xp[j] >> dshift);
                        }
                    }
                    int64_t pred = sum >> rshift;
                    if (has_clamp) pred = std::clamp(pred, clamp.lo, clamp.hi);
                    r = full_x[gi] - pred;
                }
                if (residual_exceeds_38(r)) return false;
                accum.add_sample(r);
            }
            return true;
        }

        inline void eval_lpc_full_scalar_range_pair(const int64_t *full_x, int pos, int k_begin, int k_end,
                                                    const ExpandedLpc &lpc_a, const ExpandedLpc &lpc_b, int dshift,
                                                    const RangeClamp &clamp, FullBitsAccum &accum_a,
                                                    FullBitsAccum &accum_b, bool &ok_a, bool &ok_b,
                                                    const PreparedLpcInput *prep = nullptr,
                                                    const int64_t *pre_r = nullptr, int pre_r_len = 0) noexcept {
            int k = k_begin;
            if (pos == 0 && pre_r != nullptr && k < pre_r_len) {
                int const pe = std::min(k_end, pre_r_len);
                for (; k < pe; ++k) {
                    int64_t const rv = pre_r[k];
                    accum_a.add_sample(rv);
                    accum_b.add_sample(rv);
                }
            }
            bool const use_x32_avx2 = (prep != nullptr && prep->dshift == dshift && prep->base == 0 &&
                                       prep->max_ab <= 1073741823LL && takx::simd::cpu_supports_avx2());
            int const P_a = lpc_a.order;
            int const P_b = lpc_b.order;
            int const rshift = lpc_a.qbits - dshift;
            int64_t const bias = lpc_round_bias(lpc_a.qbits, dshift);
            bool const has_clamp = clamp.active;
            if (use_x32_avx2 && ok_a && ok_b) {
                for (; k < k_end; ++k) {
                    int const gi = pos + k;
                    if (gi >= 8 && gi < P_a && gi < P_b && gi < lpc_a.prog_len && gi < lpc_b.prog_len) {
                        int64_t sa = 0, sb = 0;
                        lpc_dot_i32_pair_avx2(lpc_a.prog_rev_row(gi), lpc_b.prog_rev_row(gi), prep->x32.data(), gi, sa,
                                              sb);
                        int64_t pa = (bias + sa) >> rshift;
                        int64_t pb = (bias + sb) >> rshift;
                        if (has_clamp) {
                            pa = std::clamp(pa, clamp.lo, clamp.hi);
                            pb = std::clamp(pb, clamp.lo, clamp.hi);
                        }
                        int64_t const ra = full_x[gi] - pa;
                        int64_t const rb = full_x[gi] - pb;
                        if (residual_exceeds_38(ra)) ok_a = false;
                        if (residual_exceeds_38(rb)) ok_b = false;
                        if (!ok_a || !ok_b) {
                            if (ok_a) accum_a.add_sample(ra);
                            if (ok_b) accum_b.add_sample(rb);
                            ++k;
                            break;
                        }
                        accum_a.add_sample(ra);
                        accum_b.add_sample(rb);
                    } else {
                        break;
                    }
                }
            }
            if (k < k_end) {
                if (ok_a) ok_a = eval_lpc_full_scalar_range(full_x, pos, k, k_end, lpc_a, dshift, clamp, accum_a, prep);
                if (ok_b) ok_b = eval_lpc_full_scalar_range(full_x, pos, k, k_end, lpc_b, dshift, clamp, accum_b, prep);
            }
        }
    } // namespace

    // Aligned-segment helper: ensures AVX2 loops only emit full aligned segment flushes when (pos_in_seg & (S-1)) == 0.
    // Since caller runs scalar warmup up to k_start, we can align k_start to a multiple of S AND ensure
    // for any block crossing a 128-sample boundary we flush cleanly at sample granularity.
    template <bool HasClamp, int NBlocks, bool SumFits>
    TAKX_LPC_AVX2_INLINE void
    lpc_fwd_full_bits_i16_hoisted_aligned_avx2(const int16_t *__restrict hist_x16, const int64_t *__restrict raw_x,
                                               int n_vec, const int16_t *fpad, int rshift, __m256i vbias, __m256i vsign,
                                               __m256i vsign_sh, __m256i vclo, __m256i vchi, __m256i v_2p38,
                                               __m256i v_lim_xor, __m256i &vovf, FullBitsAccum &accum) noexcept {
        __m256i const vf0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + 0));
        __m256i const vf1 =
            (NBlocks >= 2) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + 16)) : _mm256_setzero_si256();
        __m256i const vf2 =
            (NBlocks >= 3) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + 32)) : _mm256_setzero_si256();
        __m256i const vf3 =
            (NBlocks >= 4) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + 48)) : _mm256_setzero_si256();
        __m256i vor = _mm256_setzero_si256();
        __m256i vsum = _mm256_setzero_si256();
        int cur_end = 128 - accum.pos_in_seg;
        int flushed_i = 0;
        for (int i = 0; i < n_vec; i += 8) {
            __m256i d03, d47;
            lpc_dot8_i16_hoisted_avx2<NBlocks, SumFits>(hist_x16 + i, vf0, vf1, vf2, vf3, d03, d47);
            __m256i const p03 = _mm256_add_epi64(vbias, d03);
            __m256i const p47 = _mm256_add_epi64(vbias, d47);
            emit_res4_accum_avx2<HasClamp>(p03, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor, vovf,
                                           vor, vsum);
            emit_res4_accum_avx2<HasClamp>(p47, raw_x + i + 4, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                           vovf, vor, vsum);
            if (i + 8 == cur_end) {
                flush_full_seg_avx2(accum, vor, vsum);
                flushed_i = i + 8;
                cur_end += 128;
            }
        }
        int const leftover = n_vec - flushed_i;
        if (leftover > 0) add_partial_full_avx2(accum, vor, vsum, leftover);
    }

    template <bool HasClamp, int NBlocks, bool HiSumFits, bool LoSumFits>
    TAKX_LPC_AVX2_INLINE void lpc_fwd_full_bits_split12_hoisted_aligned_avx2(
        const int16_t *__restrict hist_hi, const int16_t *__restrict hist_lo, const int64_t *__restrict raw_x,
        int n_vec, const int16_t *fpad, int rshift, __m256i vbias, __m256i vsign, __m256i vsign_sh, __m256i vclo,
        __m256i vchi, __m256i v_2p38, __m256i v_lim_xor, __m256i &vovf, FullBitsAccum &accum) noexcept {
        __m256i const vf0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + 0));
        __m256i const vf1 =
            (NBlocks >= 2) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + 16)) : _mm256_setzero_si256();
        __m256i const vf2 =
            (NBlocks >= 3) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + 32)) : _mm256_setzero_si256();
        __m256i const vf3 =
            (NBlocks >= 4) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fpad + 48)) : _mm256_setzero_si256();
        __m256i vor = _mm256_setzero_si256();
        __m256i vsum = _mm256_setzero_si256();
        int cur_end = 128 - accum.pos_in_seg;
        int flushed_i = 0;
        for (int i = 0; i < n_vec; i += 8) {
            __m256i vh03, vh47, vl03, vl47;
            lpc_dot8_i16_hoisted_avx2<NBlocks, HiSumFits>(hist_hi + i, vf0, vf1, vf2, vf3, vh03, vh47);
            lpc_dot8_i16_hoisted_avx2<NBlocks, LoSumFits>(hist_lo + i, vf0, vf1, vf2, vf3, vl03, vl47);
            __m256i const p03 = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vh03, 12)), vl03);
            __m256i const p47 = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vh47, 12)), vl47);
            emit_res4_accum_avx2<HasClamp>(p03, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor, vovf,
                                           vor, vsum);
            emit_res4_accum_avx2<HasClamp>(p47, raw_x + i + 4, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                           vovf, vor, vsum);
            if (i + 8 == cur_end) {
                flush_full_seg_avx2(accum, vor, vsum);
                flushed_i = i + 8;
                cur_end += 128;
            }
        }
        int const leftover = n_vec - flushed_i;
        if (leftover > 0) add_partial_full_avx2(accum, vor, vsum, leftover);
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    bool lpc_fwd_full_bits_i16_avx2(const int16_t *__restrict hist_x16, const int64_t *__restrict raw_x, int n_vec,
                                    const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp, FullBitsAccum &accum,
                                    int32_t max_ab) noexcept {
        int const P = lpc.order;
        int const qbits = lpc.qbits;
        bool const use_c_split = lpc.fits_c_split;
        uint16_t const hi_mask = use_c_split ? lpc.c_hi_blk_mask : uint16_t{0u};
        int const n_ovf = use_c_split ? 0 : lpc.n_ovf;
        int const p_pad = (P + 15) & ~15;
        alignas(32) int16_t local_fpad[256];
        LpcLaneChunk local_lane_chunks[16];
        const int16_t *fpad = use_c_split ? lpc.c_lo16.data() : lpc.c_rev16.data();
        const int16_t *chipad = lpc.c_hi16.data();
        const LpcLaneChunk *lchunks =
            (use_c_split && hi_mask != 0u) ? lpc.clo_lane_chunks.data() : lpc.lane_chunks.data();
        int n_lchunks = use_c_split ? lpc.n_clo_lane_chunks : lpc.n_lane_chunks;
        int64_t sum_abs_c16 = use_c_split ? lpc.sum_abs_clo16 : lpc.sum_abs_c16;
        if (n_lchunks <= 0) {
            std::memcpy(local_fpad, fpad, static_cast<size_t>(P) * sizeof(int16_t));
            std::memset(local_fpad + P, 0, static_cast<size_t>(p_pad - P) * sizeof(int16_t));
            n_lchunks = build_lpc_i16_lane_chunks(local_fpad, p_pad, local_lane_chunks);
            sum_abs_c16 = 0;
            for (int j = 0; j < P; ++j) sum_abs_c16 += std::abs(static_cast<int64_t>(local_fpad[j]));
            fpad = local_fpad;
            lchunks = local_lane_chunks;
        }
        bool const sum_fits_i32 = (static_cast<int64_t>(max_ab) * sum_abs_c16 <= 2140000000LL);
        bool const lane_fits_i32 =
            use_c_split && (static_cast<int64_t>(max_ab) * lpc.max_lane_sum_clo16 <= 2140000000LL);
        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        __m256i const vbias = _mm256_set1_epi64x(bias);
        __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
        __m256i const vsign_sh = _mm256_set1_epi64x((rshift > 0) ? (1LL << (63 - rshift)) : 0LL);
        __m256i const vclo = _mm256_set1_epi64x(clamp.lo);
        __m256i const vchi = _mm256_set1_epi64x(clamp.hi);
        __m256i const v_2p38 = _mm256_set1_epi64x(1LL << 38);
        __m256i const v_lim_xor = _mm256_set1_epi64x(static_cast<int64_t>((2ULL << 38) ^ 0x8000000000000000ULL));
        __m256i vovf = _mm256_setzero_si256();

        if (hi_mask == 0u && n_ovf == 0 && (sum_fits_i32 || lane_fits_i32 || n_lchunks == 1) &&
            (p_pad == 16 || p_pad == 32)) {
            if (sum_fits_i32) {
                if (p_pad == 16) {
                    lpc_fwd_full_bits_i16_hoisted_aligned_avx2<HasClamp, 1, true>(hist_x16, raw_x, n_vec, fpad, rshift,
                                                                                  vbias, vsign, vsign_sh, vclo, vchi,
                                                                                  v_2p38, v_lim_xor, vovf, accum);
                } else {
                    lpc_fwd_full_bits_i16_hoisted_aligned_avx2<HasClamp, 2, true>(hist_x16, raw_x, n_vec, fpad, rshift,
                                                                                  vbias, vsign, vsign_sh, vclo, vchi,
                                                                                  v_2p38, v_lim_xor, vovf, accum);
                }
            } else {
                if (p_pad == 16) {
                    lpc_fwd_full_bits_i16_hoisted_aligned_avx2<HasClamp, 1, false>(hist_x16, raw_x, n_vec, fpad, rshift,
                                                                                   vbias, vsign, vsign_sh, vclo, vchi,
                                                                                   v_2p38, v_lim_xor, vovf, accum);
                } else {
                    lpc_fwd_full_bits_i16_hoisted_aligned_avx2<HasClamp, 2, false>(hist_x16, raw_x, n_vec, fpad, rshift,
                                                                                   vbias, vsign, vsign_sh, vclo, vchi,
                                                                                   v_2p38, v_lim_xor, vovf, accum);
                }
            }
            return _mm256_testz_si256(vovf, vovf) != 0;
        }

        __m256i vor = _mm256_setzero_si256();
        __m256i vsum = _mm256_setzero_si256();
        int cur_end = 128 - accum.pos_in_seg;
        int flushed_i = 0;
        bool const hi_sum_fit = (static_cast<int64_t>(max_ab) * lpc.sum_abs_chi16 <= 2140000000LL);
        bool const hi_lane_fit = hi_sum_fit || (static_cast<int64_t>(max_ab) * lpc.max_lane_sum_chi16 <= 2140000000LL);
        for (int i = 0; i < n_vec; i += 8) {
            const int16_t *r0 = hist_x16 + i;
            __m256i p03 = vbias, p47 = vbias;
            __m256i d03, d47;
            lpc_dot8_i16_avx2(r0, fpad, p_pad, lchunks, n_lchunks, sum_fits_i32, lane_fits_i32, d03, d47);
            p03 = _mm256_add_epi64(p03, d03);
            p47 = _mm256_add_epi64(p47, d47);
            if (hi_mask != 0u) {
                __m256i h03, h47;
                lpc_hi_blk_dot8_i16_avx2(r0, chipad, hi_mask, hi_sum_fit, hi_lane_fit, h03, h47);
                p03 = _mm256_add_epi64(p03, _mm256_slli_epi64(h03, 15));
                p47 = _mm256_add_epi64(p47, _mm256_slli_epi64(h47, 15));
            } else if (n_ovf > 0) {
                for (int u = 0; u < n_ovf; ++u) {
                    int const oi = lpc.ovf_idx[static_cast<size_t>(u)];
                    __m256i const vrem = _mm256_set1_epi64x(static_cast<int64_t>(lpc.ovf_rem[static_cast<size_t>(u)]));
                    const int16_t *rp = r0 + oi;
                    __m256i const x03 = _mm256_cvtepi16_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(rp)));
                    __m256i const x47 =
                        _mm256_cvtepi16_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(rp + 4)));
                    p03 = _mm256_add_epi64(p03, _mm256_mul_epi32(vrem, x03));
                    p47 = _mm256_add_epi64(p47, _mm256_mul_epi32(vrem, x47));
                }
            }
            emit_res4_accum_avx2<HasClamp>(p03, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor, vovf,
                                           vor, vsum);
            emit_res4_accum_avx2<HasClamp>(p47, raw_x + i + 4, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                           vovf, vor, vsum);
            if (i + 8 == cur_end) {
                flush_full_seg_avx2(accum, vor, vsum);
                flushed_i = i + 8;
                cur_end += 128;
            }
        }
        int const leftover = n_vec - flushed_i;
        if (leftover > 0) add_partial_full_avx2(accum, vor, vsum, leftover);
        return _mm256_testz_si256(vovf, vovf) != 0;
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    bool lpc_fwd_full_bits_split12_avx2(const int16_t *__restrict hist_hi, const int16_t *__restrict hist_lo,
                                        const int64_t *__restrict raw_x, int n_vec, const ExpandedLpc &lpc, int dshift,
                                        const RangeClamp &clamp, int32_t max_hi, FullBitsAccum &accum) noexcept {
        int const P = lpc.order;
        int const qbits = lpc.qbits;
        int const p_pad = (P + 15) & ~15;
        uint16_t const hi_mask = lpc.c_hi_blk_mask;
        const int16_t *fpad = lpc.c_lo16.data();
        const int16_t *chipad = lpc.c_hi16.data();
        const LpcLaneChunk *lchunks = lpc.clo_lane_chunks.data();
        int n_lchunks = lpc.n_clo_lane_chunks;
        int64_t sum_abs_clo = lpc.sum_abs_clo16;
        LpcLaneChunk local_chunks[16];
        if (n_lchunks <= 0) {
            n_lchunks = build_lpc_i16_lane_chunks(fpad, p_pad, local_chunks);
            lchunks = local_chunks;
            sum_abs_clo = 0;
            for (int j = 0; j < P; ++j) sum_abs_clo += std::abs(static_cast<int64_t>(fpad[j]));
        }
        bool const hi_fits_i32 = (static_cast<int64_t>(max_hi) * sum_abs_clo <= 2140000000LL);
        bool const hi_lane_fits =
            hi_fits_i32 || (static_cast<int64_t>(max_hi) * lpc.max_lane_sum_clo16 <= 2140000000LL);
        bool const lo_fits_i32 = (2048LL * sum_abs_clo <= 2140000000LL);
        bool const lo_lane_fits = lo_fits_i32 || (2048LL * lpc.max_lane_sum_clo16 <= 2140000000LL);
        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        __m256i const vbias = _mm256_set1_epi64x(bias);
        __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
        __m256i const vsign_sh = _mm256_set1_epi64x((rshift > 0) ? (1LL << (63 - rshift)) : 0LL);
        __m256i const vclo = _mm256_set1_epi64x(clamp.lo);
        __m256i const vchi = _mm256_set1_epi64x(clamp.hi);
        __m256i const v_2p38 = _mm256_set1_epi64x(1LL << 38);
        __m256i const v_lim_xor = _mm256_set1_epi64x(static_cast<int64_t>((2ULL << 38) ^ 0x8000000000000000ULL));
        __m256i vovf = _mm256_setzero_si256();

        if (hi_mask == 0u && (hi_fits_i32 || hi_lane_fits || n_lchunks == 1) &&
            (lo_fits_i32 || lo_lane_fits || n_lchunks == 1) && (p_pad == 16 || p_pad == 32)) {
            if (hi_fits_i32 && lo_fits_i32) {
                if (p_pad == 16) {
                    lpc_fwd_full_bits_split12_hoisted_aligned_avx2<HasClamp, 1, true, true>(
                        hist_hi, hist_lo, raw_x, n_vec, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, accum);
                } else {
                    lpc_fwd_full_bits_split12_hoisted_aligned_avx2<HasClamp, 2, true, true>(
                        hist_hi, hist_lo, raw_x, n_vec, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, accum);
                }
                return _mm256_testz_si256(vovf, vovf) != 0;
            } else if (!hi_fits_i32 && lo_fits_i32) {
                if (p_pad == 16) {
                    lpc_fwd_full_bits_split12_hoisted_aligned_avx2<HasClamp, 1, false, true>(
                        hist_hi, hist_lo, raw_x, n_vec, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, accum);
                } else {
                    lpc_fwd_full_bits_split12_hoisted_aligned_avx2<HasClamp, 2, false, true>(
                        hist_hi, hist_lo, raw_x, n_vec, fpad, rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                        v_lim_xor, vovf, accum);
                }
                return _mm256_testz_si256(vovf, vovf) != 0;
            }
        }

        __m256i vor = _mm256_setzero_si256();
        __m256i vsum = _mm256_setzero_si256();
        int cur_end = 128 - accum.pos_in_seg;
        int flushed_i = 0;
        for (int i = 0; i < n_vec; i += 8) {
            const int16_t *rh0 = hist_hi + i;
            const int16_t *rl0 = hist_lo + i;
            __m256i vh03, vh47, vl03, vl47;
            lpc_dot8_i16_avx2(rh0, fpad, p_pad, lchunks, n_lchunks, hi_fits_i32, hi_lane_fits, vh03, vh47);
            lpc_dot8_i16_avx2(rl0, fpad, p_pad, lchunks, n_lchunks, lo_fits_i32, lo_lane_fits, vl03, vl47);
            __m256i p03 = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vh03, 12)), vl03);
            __m256i p47 = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vh47, 12)), vl47);
            if (hi_mask != 0u) {
                bool const hh_sum_fit = (static_cast<int64_t>(max_hi) * lpc.sum_abs_chi16 <= 2140000000LL);
                bool const hh_lane_fit =
                    hh_sum_fit || (static_cast<int64_t>(max_hi) * lpc.max_lane_sum_chi16 <= 2140000000LL);
                bool const hl_sum_fit = (2048LL * lpc.sum_abs_chi16 <= 2140000000LL);
                bool const hl_lane_fit = hl_sum_fit || (2048LL * lpc.max_lane_sum_chi16 <= 2140000000LL);
                __m256i hh03, hh47, hl03, hl47;
                lpc_hi_blk_dot8_i16_avx2(rh0, chipad, hi_mask, hh_sum_fit, hh_lane_fit, hh03, hh47);
                p03 = _mm256_add_epi64(p03, _mm256_slli_epi64(hh03, 27));
                p47 = _mm256_add_epi64(p47, _mm256_slli_epi64(hh47, 27));
                lpc_hi_blk_dot8_i16_avx2(rl0, chipad, hi_mask, hl_sum_fit, hl_lane_fit, hl03, hl47);
                p03 = _mm256_add_epi64(p03, _mm256_slli_epi64(hl03, 15));
                p47 = _mm256_add_epi64(p47, _mm256_slli_epi64(hl47, 15));
            }
            emit_res4_accum_avx2<HasClamp>(p03, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor, vovf,
                                           vor, vsum);
            emit_res4_accum_avx2<HasClamp>(p47, raw_x + i + 4, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                           vovf, vor, vsum);
            if (i + 8 == cur_end) {
                flush_full_seg_avx2(accum, vor, vsum);
                flushed_i = i + 8;
                cur_end += 128;
            }
        }
        int const leftover = n_vec - flushed_i;
        if (leftover > 0) add_partial_full_avx2(accum, vor, vsum, leftover);
        return _mm256_testz_si256(vovf, vovf) != 0;
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    bool lpc_fwd_full_bits_i32_avx2(const int32_t *__restrict hist_x32, const int64_t *__restrict raw_x, int n_vec,
                                    const ExpandedLpc &lpc, int dshift, const RangeClamp &clamp,
                                    FullBitsAccum &accum) noexcept {
        int const P = lpc.order;
        const int32_t *__restrict cr = lpc.c_rev32.data();
        int const rshift = lpc.qbits - dshift;
        int64_t const bias = lpc_round_bias(lpc.qbits, dshift);
        __m256i const vbias = _mm256_set1_epi64x(bias);
        __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
        __m256i const vsign_sh = _mm256_set1_epi64x((rshift > 0) ? (1LL << (63 - rshift)) : 0LL);
        __m256i const vclo = _mm256_set1_epi64x(clamp.lo);
        __m256i const vchi = _mm256_set1_epi64x(clamp.hi);
        __m256i const v_2p38 = _mm256_set1_epi64x(1LL << 38);
        __m256i const v_lim_xor = _mm256_set1_epi64x(static_cast<int64_t>((2ULL << 38) ^ 0x8000000000000000ULL));
        __m256i vovf = _mm256_setzero_si256();
        __m256i vor = _mm256_setzero_si256();
        __m256i vsum = _mm256_setzero_si256();
        int cur_end = 128 - accum.pos_in_seg;
        int flushed_i = 0;
        for (int i = 0; i < n_vec; i += 16) {
            const int32_t *__restrict r0 = hist_x32 + i;
            __m256i ae0 = vbias, ao0 = vbias;
            __m256i ae1 = vbias, ao1 = vbias;
            if (P > 0) {
                __m256i w0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 0));
                __m256i w1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + 8));
                int j = 0;
                for (; j + 1 < P; j += 2) {
                    __m256i const vc0 = _mm256_set1_epi32(cr[j]);
                    __m256i const vc1 = _mm256_set1_epi32(cr[j + 1]);
                    __m256i const o0 = _mm256_srli_epi64(w0, 32);
                    __m256i const o1 = _mm256_srli_epi64(w1, 32);
                    const int32_t *rjn = r0 + j + 2;
                    __m256i const wn0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rjn + 0));
                    __m256i const wn1 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rjn + 8));
                    ae0 = _mm256_add_epi64(ae0, _mm256_add_epi64(_mm256_mul_epi32(w0, vc0), _mm256_mul_epi32(o0, vc1)));
                    ao0 =
                        _mm256_add_epi64(ao0, _mm256_add_epi64(_mm256_mul_epi32(o0, vc0), _mm256_mul_epi32(wn0, vc1)));
                    ae1 = _mm256_add_epi64(ae1, _mm256_add_epi64(_mm256_mul_epi32(w1, vc0), _mm256_mul_epi32(o1, vc1)));
                    ao1 =
                        _mm256_add_epi64(ao1, _mm256_add_epi64(_mm256_mul_epi32(o1, vc0), _mm256_mul_epi32(wn1, vc1)));
                    w0 = wn0;
                    w1 = wn1;
                }
                if (j < P) {
                    __m256i const vc = _mm256_set1_epi32(cr[j]);
                    ae0 = _mm256_add_epi64(ae0, _mm256_mul_epi32(w0, vc));
                    ao0 = _mm256_add_epi64(ao0, _mm256_mul_epi32(_mm256_srli_epi64(w0, 32), vc));
                    ae1 = _mm256_add_epi64(ae1, _mm256_mul_epi32(w1, vc));
                    ao1 = _mm256_add_epi64(ao1, _mm256_mul_epi32(_mm256_srli_epi64(w1, 32), vc));
                }
            }
            emit_pair8_accum_avx2<HasClamp>(ae0, ao0, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                            vovf, vor, vsum);
            emit_pair8_accum_avx2<HasClamp>(ae1, ao1, raw_x + i + 8, rshift, vsign, vsign_sh, vclo, vchi, v_2p38,
                                            v_lim_xor, vovf, vor, vsum);
            if (i + 16 == cur_end) {
                flush_full_seg_avx2(accum, vor, vsum);
                flushed_i = i + 16;
                cur_end += 128;
            }
        }
        int const leftover = n_vec - flushed_i;
        if (leftover > 0) add_partial_full_avx2(accum, vor, vsum, leftover);
        return _mm256_testz_si256(vovf, vovf) != 0;
    }

    template <bool HasClamp, int NBlocks>
    TAKX_LPC_AVX2_INLINE void
    lpc_fwd_full_bits_i16_pair_hoisted_avx2(const int16_t *__restrict hist_x16, const int64_t *__restrict raw_x,
                                            int n_vec, const int16_t *fa, const int16_t *fb, bool fit_a, bool fit_b,
                                            int rshift, __m256i vbias, __m256i vsign, __m256i vsign_sh, __m256i vclo,
                                            __m256i vchi, __m256i v_2p38, __m256i v_lim_xor, __m256i &vovf_a,
                                            __m256i &vovf_b, FullBitsAccum &accum_a, FullBitsAccum &accum_b) noexcept {
        __m256i const vfa0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + 0));
        __m256i const vfb0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + 0));
        __m256i const vfa1 =
            (NBlocks >= 2) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + 16)) : _mm256_setzero_si256();
        __m256i const vfb1 =
            (NBlocks >= 2) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + 16)) : _mm256_setzero_si256();
        __m256i vor_a = _mm256_setzero_si256(), vsum_a = _mm256_setzero_si256();
        __m256i vor_b = _mm256_setzero_si256(), vsum_b = _mm256_setzero_si256();
        int cur_end = 128 - accum_a.pos_in_seg;
        int flushed_i = 0;
        for (int i = 0; i < n_vec; i += 4) {
            __m256i da, db;
            lpc_dot4_i16_pair_hoisted_avx2<NBlocks>(hist_x16 + i, vfa0, vfb0, vfa1, vfb1, fit_a, fit_b, da, db);
            emit_res4_accum_avx2<HasClamp>(_mm256_add_epi64(vbias, da), raw_x + i, rshift, vsign, vsign_sh, vclo, vchi,
                                           v_2p38, v_lim_xor, vovf_a, vor_a, vsum_a);
            emit_res4_accum_avx2<HasClamp>(_mm256_add_epi64(vbias, db), raw_x + i, rshift, vsign, vsign_sh, vclo, vchi,
                                           v_2p38, v_lim_xor, vovf_b, vor_b, vsum_b);
            if (i + 4 == cur_end) {
                flush_full_seg_avx2(accum_a, vor_a, vsum_a);
                flush_full_seg_avx2(accum_b, vor_b, vsum_b);
                flushed_i = i + 4;
                cur_end += 128;
            }
        }
        int const leftover = n_vec - flushed_i;
        if (leftover > 0) {
            add_partial_full_avx2(accum_a, vor_a, vsum_a, leftover);
            add_partial_full_avx2(accum_b, vor_b, vsum_b, leftover);
        }
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    void lpc_fwd_full_bits_i16_pair_avx2(const int16_t *__restrict hist_x16, const int64_t *__restrict raw_x, int n_vec,
                                         const ExpandedLpc &lpc_a, const ExpandedLpc &lpc_b, const int16_t *fa,
                                         const int16_t *fb, int P_max, uint16_t hm_a, uint16_t hm_b, bool fit_a,
                                         bool fit_b, bool allow_ovf_hi, int dshift, const RangeClamp &clamp,
                                         int32_t max_ab, FullBitsAccum &accum_a, FullBitsAccum &accum_b, bool &ok_a,
                                         bool &ok_b) noexcept {
        int const p_pad = (P_max + 15) & ~15;
        bool const use_split_a = lpc_a.fits_c_split;
        bool const use_split_b = lpc_b.fits_c_split;
        int const rshift = lpc_a.qbits - dshift;
        int64_t const bias = lpc_round_bias(lpc_a.qbits, dshift);
        __m256i const vbias = _mm256_set1_epi64x(bias);
        __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
        __m256i const vsign_sh = _mm256_set1_epi64x((rshift > 0) ? (1LL << (63 - rshift)) : 0LL);
        __m256i const vclo = _mm256_set1_epi64x(clamp.lo);
        __m256i const vchi = _mm256_set1_epi64x(clamp.hi);
        __m256i const v_2p38 = _mm256_set1_epi64x(1LL << 38);
        __m256i const v_lim_xor = _mm256_set1_epi64x(static_cast<int64_t>((2ULL << 38) ^ 0x8000000000000000ULL));
        __m256i vovf_a = _mm256_setzero_si256(), vovf_b = _mm256_setzero_si256();

        bool const no_ovf =
            (hm_a == 0u && hm_b == 0u) && (!allow_ovf_hi || (((!use_split_a && lpc_a.n_ovf == 0) || use_split_a) &&
                                                             ((!use_split_b && lpc_b.n_ovf == 0) || use_split_b)));
        if (no_ovf && (p_pad == 16 || p_pad == 32)) {
            if (p_pad == 16) {
                lpc_fwd_full_bits_i16_pair_hoisted_avx2<HasClamp, 1>(hist_x16, raw_x, n_vec, fa, fb, fit_a, fit_b,
                                                                     rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                                                                     v_lim_xor, vovf_a, vovf_b, accum_a, accum_b);
            } else {
                lpc_fwd_full_bits_i16_pair_hoisted_avx2<HasClamp, 2>(hist_x16, raw_x, n_vec, fa, fb, fit_a, fit_b,
                                                                     rshift, vbias, vsign, vsign_sh, vclo, vchi, v_2p38,
                                                                     v_lim_xor, vovf_a, vovf_b, accum_a, accum_b);
            }
            if (_mm256_testz_si256(vovf_a, vovf_a) == 0) ok_a = false;
            if (_mm256_testz_si256(vovf_b, vovf_b) == 0) ok_b = false;
            return;
        }

        __m256i vor_a = _mm256_setzero_si256(), vsum_a = _mm256_setzero_si256();
        __m256i vor_b = _mm256_setzero_si256(), vsum_b = _mm256_setzero_si256();
        int cur_end = 128 - accum_a.pos_in_seg;
        int flushed_i = 0;
        if (no_ovf && fit_a && fit_b) {
            for (int i = 0; i < n_vec; i += 4) {
                const int16_t *r0 = hist_x16 + i;
                __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
                __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
                __m256i b0 = _mm256_setzero_si256(), b1 = _mm256_setzero_si256();
                __m256i b2 = _mm256_setzero_si256(), b3 = _mm256_setzero_si256();
                int j = 0;
                for (; j + 31 < p_pad; j += 32) {
                    {
                        __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j));
                        __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j));
                        const int16_t *rj = r0 + j;
                        __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                        a0 = _mm256_add_epi32(a0, _mm256_madd_epi16(x, vfa));
                        b0 = _mm256_add_epi32(b0, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                        a1 = _mm256_add_epi32(a1, _mm256_madd_epi16(x, vfa));
                        b1 = _mm256_add_epi32(b1, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                        a2 = _mm256_add_epi32(a2, _mm256_madd_epi16(x, vfa));
                        b2 = _mm256_add_epi32(b2, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                        a3 = _mm256_add_epi32(a3, _mm256_madd_epi16(x, vfa));
                        b3 = _mm256_add_epi32(b3, _mm256_madd_epi16(x, vfb));
                    }
                    {
                        __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j + 16));
                        __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j + 16));
                        const int16_t *rj = r0 + j + 16;
                        __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                        a0 = _mm256_add_epi32(a0, _mm256_madd_epi16(x, vfa));
                        b0 = _mm256_add_epi32(b0, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                        a1 = _mm256_add_epi32(a1, _mm256_madd_epi16(x, vfa));
                        b1 = _mm256_add_epi32(b1, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                        a2 = _mm256_add_epi32(a2, _mm256_madd_epi16(x, vfa));
                        b2 = _mm256_add_epi32(b2, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                        a3 = _mm256_add_epi32(a3, _mm256_madd_epi16(x, vfa));
                        b3 = _mm256_add_epi32(b3, _mm256_madd_epi16(x, vfb));
                    }
                }
                if (j < p_pad) {
                    __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j));
                    __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j));
                    const int16_t *rj = r0 + j;
                    __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                    a0 = _mm256_add_epi32(a0, _mm256_madd_epi16(x, vfa));
                    b0 = _mm256_add_epi32(b0, _mm256_madd_epi16(x, vfb));
                    x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                    a1 = _mm256_add_epi32(a1, _mm256_madd_epi16(x, vfa));
                    b1 = _mm256_add_epi32(b1, _mm256_madd_epi16(x, vfb));
                    x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                    a2 = _mm256_add_epi32(a2, _mm256_madd_epi16(x, vfa));
                    b2 = _mm256_add_epi32(b2, _mm256_madd_epi16(x, vfb));
                    x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                    a3 = _mm256_add_epi32(a3, _mm256_madd_epi16(x, vfa));
                    b3 = _mm256_add_epi32(b3, _mm256_madd_epi16(x, vfb));
                }
                __m256i const pa = _mm256_add_epi64(vbias, hadd4_i32_to_i64_avx2(a0, a1, a2, a3));
                __m256i const pb = _mm256_add_epi64(vbias, hadd4_i32_to_i64_avx2(b0, b1, b2, b3));
                emit_res4_accum_avx2<HasClamp>(pa, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                               vovf_a, vor_a, vsum_a);
                emit_res4_accum_avx2<HasClamp>(pb, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                               vovf_b, vor_b, vsum_b);
                if (i + 4 == cur_end) {
                    flush_full_seg_avx2(accum_a, vor_a, vsum_a);
                    flush_full_seg_avx2(accum_b, vor_b, vsum_b);
                    flushed_i = i + 4;
                    cur_end += 128;
                }
            }
            int const leftover = n_vec - flushed_i;
            if (leftover > 0) {
                add_partial_full_avx2(accum_a, vor_a, vsum_a, leftover);
                add_partial_full_avx2(accum_b, vor_b, vsum_b, leftover);
            }
            if (_mm256_testz_si256(vovf_a, vovf_a) == 0) ok_a = false;
            if (_mm256_testz_si256(vovf_b, vovf_b) == 0) ok_b = false;
            return;
        }
        bool const sfa = (static_cast<int64_t>(max_ab) * lpc_a.sum_abs_chi16 <= 2140000000LL);
        bool const lfa = sfa || (static_cast<int64_t>(max_ab) * lpc_a.max_lane_sum_chi16 <= 2140000000LL);
        bool const sfb = (static_cast<int64_t>(max_ab) * lpc_b.sum_abs_chi16 <= 2140000000LL);
        bool const lfb = sfb || (static_cast<int64_t>(max_ab) * lpc_b.max_lane_sum_chi16 <= 2140000000LL);
        for (int i = 0; i < n_vec; i += 4) {
            const int16_t *r0 = hist_x16 + i;
            __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
            __m256i a2 = _mm256_setzero_si256(), a3 = _mm256_setzero_si256();
            __m256i b0 = _mm256_setzero_si256(), b1 = _mm256_setzero_si256();
            __m256i b2 = _mm256_setzero_si256(), b3 = _mm256_setzero_si256();
            for (int j = 0; j < p_pad; j += 16) {
                __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j));
                __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j));
                const int16_t *rj = r0 + j;
                __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                a0 = _mm256_add_epi32(a0, _mm256_madd_epi16(x, vfa));
                b0 = _mm256_add_epi32(b0, _mm256_madd_epi16(x, vfb));
                x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                a1 = _mm256_add_epi32(a1, _mm256_madd_epi16(x, vfa));
                b1 = _mm256_add_epi32(b1, _mm256_madd_epi16(x, vfb));
                x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                a2 = _mm256_add_epi32(a2, _mm256_madd_epi16(x, vfa));
                b2 = _mm256_add_epi32(b2, _mm256_madd_epi16(x, vfb));
                x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                a3 = _mm256_add_epi32(a3, _mm256_madd_epi16(x, vfa));
                b3 = _mm256_add_epi32(b3, _mm256_madd_epi16(x, vfb));
            }
            __m256i pa, pb;
            if (fit_a) {
                pa = _mm256_add_epi64(vbias, hadd4_i32_to_i64_avx2(a0, a1, a2, a3));
            } else {
                __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                madd_accum4_i64_avx2(a0, a1, a2, a3, u01, u23);
                pa = _mm256_add_epi64(vbias, madd_extract4_vec_i64_avx2(u01, u23));
            }
            if (fit_b) {
                pb = _mm256_add_epi64(vbias, hadd4_i32_to_i64_avx2(b0, b1, b2, b3));
            } else {
                __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                madd_accum4_i64_avx2(b0, b1, b2, b3, u01, u23);
                pb = _mm256_add_epi64(vbias, madd_extract4_vec_i64_avx2(u01, u23));
            }
            if (allow_ovf_hi) {
                if (hm_a != 0u && hm_a == hm_b) {
                    __m256i ha, hb;
                    lpc_hi_blk_dot4_pair_i16_avx2(r0, lpc_a.c_hi16.data(), lpc_b.c_hi16.data(), hm_a, sfa, lfa, sfb,
                                                  lfb, ha, hb);
                    pa = _mm256_add_epi64(pa, _mm256_slli_epi64(ha, 15));
                    pb = _mm256_add_epi64(pb, _mm256_slli_epi64(hb, 15));
                } else {
                    if (hm_a != 0u) {
                        __m256i const h03 = lpc_hi_blk_dot4_i16_avx2(r0, lpc_a.c_hi16.data(), hm_a, sfa, lfa);
                        pa = _mm256_add_epi64(pa, _mm256_slli_epi64(h03, 15));
                    } else if (!use_split_a && lpc_a.n_ovf > 0) {
                        for (int u = 0; u < lpc_a.n_ovf; ++u) {
                            int const oi = lpc_a.ovf_idx[static_cast<size_t>(u)];
                            __m256i const vrem =
                                _mm256_set1_epi64x(static_cast<int64_t>(lpc_a.ovf_rem[static_cast<size_t>(u)]));
                            __m256i const x03 =
                                _mm256_cvtepi16_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(r0 + oi)));
                            pa = _mm256_add_epi64(pa, _mm256_mul_epi32(vrem, x03));
                        }
                    }
                    if (hm_b != 0u) {
                        __m256i const h03 = lpc_hi_blk_dot4_i16_avx2(r0, lpc_b.c_hi16.data(), hm_b, sfb, lfb);
                        pb = _mm256_add_epi64(pb, _mm256_slli_epi64(h03, 15));
                    } else if (!use_split_b && lpc_b.n_ovf > 0) {
                        for (int u = 0; u < lpc_b.n_ovf; ++u) {
                            int const oi = lpc_b.ovf_idx[static_cast<size_t>(u)];
                            __m256i const vrem =
                                _mm256_set1_epi64x(static_cast<int64_t>(lpc_b.ovf_rem[static_cast<size_t>(u)]));
                            __m256i const x03 =
                                _mm256_cvtepi16_epi64(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(r0 + oi)));
                            pb = _mm256_add_epi64(pb, _mm256_mul_epi32(vrem, x03));
                        }
                    }
                }
            }
            emit_res4_accum_avx2<HasClamp>(pa, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                           vovf_a, vor_a, vsum_a);
            emit_res4_accum_avx2<HasClamp>(pb, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                           vovf_b, vor_b, vsum_b);
            if (i + 4 == cur_end) {
                flush_full_seg_avx2(accum_a, vor_a, vsum_a);
                flush_full_seg_avx2(accum_b, vor_b, vsum_b);
                flushed_i = i + 4;
                cur_end += 128;
            }
        }
        int const leftover = n_vec - flushed_i;
        if (leftover > 0) {
            add_partial_full_avx2(accum_a, vor_a, vsum_a, leftover);
            add_partial_full_avx2(accum_b, vor_b, vsum_b, leftover);
        }
        if (_mm256_testz_si256(vovf_a, vovf_a) == 0) ok_a = false;
        if (_mm256_testz_si256(vovf_b, vovf_b) == 0) ok_b = false;
    }

    template <bool HasClamp, int NBlocks>
    TAKX_LPC_AVX2_INLINE void lpc_fwd_full_bits_split12_pair_hoisted_avx2(
        const int16_t *__restrict hist_hi, const int16_t *__restrict hist_lo, const int64_t *__restrict raw_x,
        int n_vec, const int16_t *fa, const int16_t *fb, bool hi_fit_a, bool hi_fit_b, bool lo_fit_a, bool lo_fit_b,
        int rshift, __m256i vbias, __m256i vsign, __m256i vsign_sh, __m256i vclo, __m256i vchi, __m256i v_2p38,
        __m256i v_lim_xor, __m256i &vovf_a, __m256i &vovf_b, FullBitsAccum &accum_a, FullBitsAccum &accum_b) noexcept {
        __m256i const vfa0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + 0));
        __m256i const vfb0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + 0));
        __m256i const vfa1 =
            (NBlocks >= 2) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + 16)) : _mm256_setzero_si256();
        __m256i const vfb1 =
            (NBlocks >= 2) ? _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + 16)) : _mm256_setzero_si256();
        __m256i vor_a = _mm256_setzero_si256(), vsum_a = _mm256_setzero_si256();
        __m256i vor_b = _mm256_setzero_si256(), vsum_b = _mm256_setzero_si256();
        int cur_end = 128 - accum_a.pos_in_seg;
        int flushed_i = 0;
        for (int i = 0; i < n_vec; i += 4) {
            __m256i vha, vhb, vla, vlb;
            lpc_dot4_i16_pair_hoisted_avx2<NBlocks>(hist_hi + i, vfa0, vfb0, vfa1, vfb1, hi_fit_a, hi_fit_b, vha, vhb);
            lpc_dot4_i16_pair_hoisted_avx2<NBlocks>(hist_lo + i, vfa0, vfb0, vfa1, vfb1, lo_fit_a, lo_fit_b, vla, vlb);
            __m256i const pa = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vha, 12)), vla);
            __m256i const pb = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vhb, 12)), vlb);
            emit_res4_accum_avx2<HasClamp>(pa, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                           vovf_a, vor_a, vsum_a);
            emit_res4_accum_avx2<HasClamp>(pb, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                           vovf_b, vor_b, vsum_b);
            if (i + 4 == cur_end) {
                flush_full_seg_avx2(accum_a, vor_a, vsum_a);
                flush_full_seg_avx2(accum_b, vor_b, vsum_b);
                flushed_i = i + 4;
                cur_end += 128;
            }
        }
        int const leftover = n_vec - flushed_i;
        if (leftover > 0) {
            add_partial_full_avx2(accum_a, vor_a, vsum_a, leftover);
            add_partial_full_avx2(accum_b, vor_b, vsum_b, leftover);
        }
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    void lpc_fwd_full_bits_split12_pair_avx2(const int16_t *__restrict hist_hi, const int16_t *__restrict hist_lo,
                                             const int64_t *__restrict raw_x, int n_vec, const ExpandedLpc &lpc_a,
                                             const ExpandedLpc &lpc_b, const int16_t *fa, const int16_t *fb, int P_max,
                                             uint16_t hm_a, uint16_t hm_b, bool hi_fit_a, bool hi_fit_b, bool lo_fit_a,
                                             bool lo_fit_b, int dshift, const RangeClamp &clamp, int32_t max_hi,
                                             FullBitsAccum &accum_a, FullBitsAccum &accum_b, bool &ok_a,
                                             bool &ok_b) noexcept {
        int const p_pad = (P_max + 15) & ~15;
        int const rshift = lpc_a.qbits - dshift;
        int64_t const bias = lpc_round_bias(lpc_a.qbits, dshift);
        __m256i const vbias = _mm256_set1_epi64x(bias);
        __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
        __m256i const vsign_sh = _mm256_set1_epi64x((rshift > 0) ? (1LL << (63 - rshift)) : 0LL);
        __m256i const vclo = _mm256_set1_epi64x(clamp.lo);
        __m256i const vchi = _mm256_set1_epi64x(clamp.hi);
        __m256i const v_2p38 = _mm256_set1_epi64x(1LL << 38);
        __m256i const v_lim_xor = _mm256_set1_epi64x(static_cast<int64_t>((2ULL << 38) ^ 0x8000000000000000ULL));
        __m256i vovf_a = _mm256_setzero_si256(), vovf_b = _mm256_setzero_si256();

        if (hm_a == 0u && hm_b == 0u && (p_pad == 16 || p_pad == 32)) {
            if (p_pad == 16) {
                lpc_fwd_full_bits_split12_pair_hoisted_avx2<HasClamp, 1>(
                    hist_hi, hist_lo, raw_x, n_vec, fa, fb, hi_fit_a, hi_fit_b, lo_fit_a, lo_fit_b, rshift, vbias,
                    vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor, vovf_a, vovf_b, accum_a, accum_b);
            } else {
                lpc_fwd_full_bits_split12_pair_hoisted_avx2<HasClamp, 2>(
                    hist_hi, hist_lo, raw_x, n_vec, fa, fb, hi_fit_a, hi_fit_b, lo_fit_a, lo_fit_b, rshift, vbias,
                    vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor, vovf_a, vovf_b, accum_a, accum_b);
            }
            if (_mm256_testz_si256(vovf_a, vovf_a) == 0) ok_a = false;
            if (_mm256_testz_si256(vovf_b, vovf_b) == 0) ok_b = false;
            return;
        }

        __m256i vor_a = _mm256_setzero_si256(), vsum_a = _mm256_setzero_si256();
        __m256i vor_b = _mm256_setzero_si256(), vsum_b = _mm256_setzero_si256();
        int cur_end = 128 - accum_a.pos_in_seg;
        int flushed_i = 0;
        if (hm_a == 0u && hm_b == 0u && hi_fit_a && hi_fit_b && lo_fit_a && lo_fit_b) {
            for (int i = 0; i < n_vec; i += 4) {
                const int16_t *rh0 = hist_hi + i;
                const int16_t *rl0 = hist_lo + i;
                __m256i ah0 = _mm256_setzero_si256(), ah1 = _mm256_setzero_si256();
                __m256i ah2 = _mm256_setzero_si256(), ah3 = _mm256_setzero_si256();
                __m256i bh0 = _mm256_setzero_si256(), bh1 = _mm256_setzero_si256();
                __m256i bh2 = _mm256_setzero_si256(), bh3 = _mm256_setzero_si256();
                int j = 0;
                for (; j + 31 < p_pad; j += 32) {
                    {
                        __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j));
                        __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j));
                        const int16_t *rj = rh0 + j;
                        __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                        ah0 = _mm256_add_epi32(ah0, _mm256_madd_epi16(x, vfa));
                        bh0 = _mm256_add_epi32(bh0, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                        ah1 = _mm256_add_epi32(ah1, _mm256_madd_epi16(x, vfa));
                        bh1 = _mm256_add_epi32(bh1, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                        ah2 = _mm256_add_epi32(ah2, _mm256_madd_epi16(x, vfa));
                        bh2 = _mm256_add_epi32(bh2, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                        ah3 = _mm256_add_epi32(ah3, _mm256_madd_epi16(x, vfa));
                        bh3 = _mm256_add_epi32(bh3, _mm256_madd_epi16(x, vfb));
                    }
                    {
                        __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j + 16));
                        __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j + 16));
                        const int16_t *rj = rh0 + j + 16;
                        __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                        ah0 = _mm256_add_epi32(ah0, _mm256_madd_epi16(x, vfa));
                        bh0 = _mm256_add_epi32(bh0, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                        ah1 = _mm256_add_epi32(ah1, _mm256_madd_epi16(x, vfa));
                        bh1 = _mm256_add_epi32(bh1, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                        ah2 = _mm256_add_epi32(ah2, _mm256_madd_epi16(x, vfa));
                        bh2 = _mm256_add_epi32(bh2, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                        ah3 = _mm256_add_epi32(ah3, _mm256_madd_epi16(x, vfa));
                        bh3 = _mm256_add_epi32(bh3, _mm256_madd_epi16(x, vfb));
                    }
                }
                if (j < p_pad) {
                    __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j));
                    __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j));
                    const int16_t *rj = rh0 + j;
                    __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                    ah0 = _mm256_add_epi32(ah0, _mm256_madd_epi16(x, vfa));
                    bh0 = _mm256_add_epi32(bh0, _mm256_madd_epi16(x, vfb));
                    x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                    ah1 = _mm256_add_epi32(ah1, _mm256_madd_epi16(x, vfa));
                    bh1 = _mm256_add_epi32(bh1, _mm256_madd_epi16(x, vfb));
                    x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                    ah2 = _mm256_add_epi32(ah2, _mm256_madd_epi16(x, vfa));
                    bh2 = _mm256_add_epi32(bh2, _mm256_madd_epi16(x, vfb));
                    x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                    ah3 = _mm256_add_epi32(ah3, _mm256_madd_epi16(x, vfa));
                    bh3 = _mm256_add_epi32(bh3, _mm256_madd_epi16(x, vfb));
                }
                __m256i const vha = hadd4_i32_to_i64_avx2(ah0, ah1, ah2, ah3);
                __m256i const vhb = hadd4_i32_to_i64_avx2(bh0, bh1, bh2, bh3);

                __m256i al0 = _mm256_setzero_si256(), al1 = _mm256_setzero_si256();
                __m256i al2 = _mm256_setzero_si256(), al3 = _mm256_setzero_si256();
                __m256i bl0 = _mm256_setzero_si256(), bl1 = _mm256_setzero_si256();
                __m256i bl2 = _mm256_setzero_si256(), bl3 = _mm256_setzero_si256();
                j = 0;
                for (; j + 31 < p_pad; j += 32) {
                    {
                        __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j));
                        __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j));
                        const int16_t *rj = rl0 + j;
                        __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                        al0 = _mm256_add_epi32(al0, _mm256_madd_epi16(x, vfa));
                        bl0 = _mm256_add_epi32(bl0, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                        al1 = _mm256_add_epi32(al1, _mm256_madd_epi16(x, vfa));
                        bl1 = _mm256_add_epi32(bl1, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                        al2 = _mm256_add_epi32(al2, _mm256_madd_epi16(x, vfa));
                        bl2 = _mm256_add_epi32(bl2, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                        al3 = _mm256_add_epi32(al3, _mm256_madd_epi16(x, vfa));
                        bl3 = _mm256_add_epi32(bl3, _mm256_madd_epi16(x, vfb));
                    }
                    {
                        __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j + 16));
                        __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j + 16));
                        const int16_t *rj = rl0 + j + 16;
                        __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                        al0 = _mm256_add_epi32(al0, _mm256_madd_epi16(x, vfa));
                        bl0 = _mm256_add_epi32(bl0, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                        al1 = _mm256_add_epi32(al1, _mm256_madd_epi16(x, vfa));
                        bl1 = _mm256_add_epi32(bl1, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                        al2 = _mm256_add_epi32(al2, _mm256_madd_epi16(x, vfa));
                        bl2 = _mm256_add_epi32(bl2, _mm256_madd_epi16(x, vfb));
                        x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                        al3 = _mm256_add_epi32(al3, _mm256_madd_epi16(x, vfa));
                        bl3 = _mm256_add_epi32(bl3, _mm256_madd_epi16(x, vfb));
                    }
                }
                if (j < p_pad) {
                    __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j));
                    __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j));
                    const int16_t *rj = rl0 + j;
                    __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                    al0 = _mm256_add_epi32(al0, _mm256_madd_epi16(x, vfa));
                    bl0 = _mm256_add_epi32(bl0, _mm256_madd_epi16(x, vfb));
                    x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                    al1 = _mm256_add_epi32(al1, _mm256_madd_epi16(x, vfa));
                    bl1 = _mm256_add_epi32(bl1, _mm256_madd_epi16(x, vfb));
                    x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                    al2 = _mm256_add_epi32(al2, _mm256_madd_epi16(x, vfa));
                    bl2 = _mm256_add_epi32(bl2, _mm256_madd_epi16(x, vfb));
                    x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                    al3 = _mm256_add_epi32(al3, _mm256_madd_epi16(x, vfa));
                    bl3 = _mm256_add_epi32(bl3, _mm256_madd_epi16(x, vfb));
                }
                __m256i const vla = hadd4_i32_to_i64_avx2(al0, al1, al2, al3);
                __m256i const vlb = hadd4_i32_to_i64_avx2(bl0, bl1, bl2, bl3);
                __m256i const pa = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vha, 12)), vla);
                __m256i const pb = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vhb, 12)), vlb);
                emit_res4_accum_avx2<HasClamp>(pa, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                               vovf_a, vor_a, vsum_a);
                emit_res4_accum_avx2<HasClamp>(pb, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                               vovf_b, vor_b, vsum_b);
                if (i + 4 == cur_end) {
                    flush_full_seg_avx2(accum_a, vor_a, vsum_a);
                    flush_full_seg_avx2(accum_b, vor_b, vsum_b);
                    flushed_i = i + 4;
                    cur_end += 128;
                }
            }
            int const leftover = n_vec - flushed_i;
            if (leftover > 0) {
                add_partial_full_avx2(accum_a, vor_a, vsum_a, leftover);
                add_partial_full_avx2(accum_b, vor_b, vsum_b, leftover);
            }
            if (_mm256_testz_si256(vovf_a, vovf_a) == 0) ok_a = false;
            if (_mm256_testz_si256(vovf_b, vovf_b) == 0) ok_b = false;
            return;
        }
        bool const hhsfa = (static_cast<int64_t>(max_hi) * lpc_a.sum_abs_chi16 <= 2140000000LL);
        bool const hhlfa = hhsfa || (static_cast<int64_t>(max_hi) * lpc_a.max_lane_sum_chi16 <= 2140000000LL);
        bool const hhsfb = (static_cast<int64_t>(max_hi) * lpc_b.sum_abs_chi16 <= 2140000000LL);
        bool const hhlfb = hhsfb || (static_cast<int64_t>(max_hi) * lpc_b.max_lane_sum_chi16 <= 2140000000LL);
        bool const hlsfa = (2048LL * lpc_a.sum_abs_chi16 <= 2140000000LL);
        bool const hllfa = hlsfa || (2048LL * lpc_a.max_lane_sum_chi16 <= 2140000000LL);
        bool const hlsfb = (2048LL * lpc_b.sum_abs_chi16 <= 2140000000LL);
        bool const hllfb = hlsfb || (2048LL * lpc_b.max_lane_sum_chi16 <= 2140000000LL);
        for (int i = 0; i < n_vec; i += 4) {
            const int16_t *rh0 = hist_hi + i;
            const int16_t *rl0 = hist_lo + i;
            __m256i ah0 = _mm256_setzero_si256(), ah1 = _mm256_setzero_si256();
            __m256i ah2 = _mm256_setzero_si256(), ah3 = _mm256_setzero_si256();
            __m256i bh0 = _mm256_setzero_si256(), bh1 = _mm256_setzero_si256();
            __m256i bh2 = _mm256_setzero_si256(), bh3 = _mm256_setzero_si256();
            for (int j = 0; j < p_pad; j += 16) {
                __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j));
                __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j));
                const int16_t *rj = rh0 + j;
                __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                ah0 = _mm256_add_epi32(ah0, _mm256_madd_epi16(x, vfa));
                bh0 = _mm256_add_epi32(bh0, _mm256_madd_epi16(x, vfb));
                x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                ah1 = _mm256_add_epi32(ah1, _mm256_madd_epi16(x, vfa));
                bh1 = _mm256_add_epi32(bh1, _mm256_madd_epi16(x, vfb));
                x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                ah2 = _mm256_add_epi32(ah2, _mm256_madd_epi16(x, vfa));
                bh2 = _mm256_add_epi32(bh2, _mm256_madd_epi16(x, vfb));
                x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                ah3 = _mm256_add_epi32(ah3, _mm256_madd_epi16(x, vfa));
                bh3 = _mm256_add_epi32(bh3, _mm256_madd_epi16(x, vfb));
            }
            __m256i vha, vhb;
            if (hi_fit_a) {
                vha = hadd4_i32_to_i64_avx2(ah0, ah1, ah2, ah3);
            } else {
                __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                madd_accum4_i64_avx2(ah0, ah1, ah2, ah3, u01, u23);
                vha = madd_extract4_vec_i64_avx2(u01, u23);
            }
            if (hi_fit_b) {
                vhb = hadd4_i32_to_i64_avx2(bh0, bh1, bh2, bh3);
            } else {
                __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                madd_accum4_i64_avx2(bh0, bh1, bh2, bh3, u01, u23);
                vhb = madd_extract4_vec_i64_avx2(u01, u23);
            }

            __m256i al0 = _mm256_setzero_si256(), al1 = _mm256_setzero_si256();
            __m256i al2 = _mm256_setzero_si256(), al3 = _mm256_setzero_si256();
            __m256i bl0 = _mm256_setzero_si256(), bl1 = _mm256_setzero_si256();
            __m256i bl2 = _mm256_setzero_si256(), bl3 = _mm256_setzero_si256();
            for (int j = 0; j < p_pad; j += 16) {
                __m256i const vfa = _mm256_load_si256(reinterpret_cast<const __m256i *>(fa + j));
                __m256i const vfb = _mm256_load_si256(reinterpret_cast<const __m256i *>(fb + j));
                const int16_t *rj = rl0 + j;
                __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 0));
                al0 = _mm256_add_epi32(al0, _mm256_madd_epi16(x, vfa));
                bl0 = _mm256_add_epi32(bl0, _mm256_madd_epi16(x, vfb));
                x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 1));
                al1 = _mm256_add_epi32(al1, _mm256_madd_epi16(x, vfa));
                bl1 = _mm256_add_epi32(bl1, _mm256_madd_epi16(x, vfb));
                x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 2));
                al2 = _mm256_add_epi32(al2, _mm256_madd_epi16(x, vfa));
                bl2 = _mm256_add_epi32(bl2, _mm256_madd_epi16(x, vfb));
                x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(rj + 3));
                al3 = _mm256_add_epi32(al3, _mm256_madd_epi16(x, vfa));
                bl3 = _mm256_add_epi32(bl3, _mm256_madd_epi16(x, vfb));
            }
            __m256i vla, vlb;
            if (lo_fit_a) {
                vla = hadd4_i32_to_i64_avx2(al0, al1, al2, al3);
            } else {
                __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                madd_accum4_i64_avx2(al0, al1, al2, al3, u01, u23);
                vla = madd_extract4_vec_i64_avx2(u01, u23);
            }
            if (lo_fit_b) {
                vlb = hadd4_i32_to_i64_avx2(bl0, bl1, bl2, bl3);
            } else {
                __m256i u01 = _mm256_setzero_si256(), u23 = _mm256_setzero_si256();
                madd_accum4_i64_avx2(bl0, bl1, bl2, bl3, u01, u23);
                vlb = madd_extract4_vec_i64_avx2(u01, u23);
            }
            __m256i pa = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vha, 12)), vla);
            __m256i pb = _mm256_add_epi64(_mm256_add_epi64(vbias, _mm256_slli_epi64(vhb, 12)), vlb);
            if (hm_a != 0u && hm_a == hm_b) {
                __m256i hha, hhb, hla, hlb;
                lpc_hi_blk_dot4_pair_i16_avx2(rh0, lpc_a.c_hi16.data(), lpc_b.c_hi16.data(), hm_a, hhsfa, hhlfa, hhsfb,
                                              hhlfb, hha, hhb);
                lpc_hi_blk_dot4_pair_i16_avx2(rl0, lpc_a.c_hi16.data(), lpc_b.c_hi16.data(), hm_a, hlsfa, hllfa, hlsfb,
                                              hllfb, hla, hlb);
                pa = _mm256_add_epi64(pa, _mm256_add_epi64(_mm256_slli_epi64(hha, 27), _mm256_slli_epi64(hla, 15)));
                pb = _mm256_add_epi64(pb, _mm256_add_epi64(_mm256_slli_epi64(hhb, 27), _mm256_slli_epi64(hlb, 15)));
            } else {
                if (hm_a != 0u) {
                    __m256i const hh03 = lpc_hi_blk_dot4_i16_avx2(rh0, lpc_a.c_hi16.data(), hm_a, hhsfa, hhlfa);
                    pa = _mm256_add_epi64(pa, _mm256_slli_epi64(hh03, 27));
                    __m256i const hl03 = lpc_hi_blk_dot4_i16_avx2(rl0, lpc_a.c_hi16.data(), hm_a, hlsfa, hllfa);
                    pa = _mm256_add_epi64(pa, _mm256_slli_epi64(hl03, 15));
                }
                if (hm_b != 0u) {
                    __m256i const hh03 = lpc_hi_blk_dot4_i16_avx2(rh0, lpc_b.c_hi16.data(), hm_b, hhsfb, hhlfb);
                    pb = _mm256_add_epi64(pb, _mm256_slli_epi64(hh03, 27));
                    __m256i const hl03 = lpc_hi_blk_dot4_i16_avx2(rl0, lpc_b.c_hi16.data(), hm_b, hlsfb, hllfb);
                    pb = _mm256_add_epi64(pb, _mm256_slli_epi64(hl03, 15));
                }
            }
            emit_res4_accum_avx2<HasClamp>(pa, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                           vovf_a, vor_a, vsum_a);
            emit_res4_accum_avx2<HasClamp>(pb, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38, v_lim_xor,
                                           vovf_b, vor_b, vsum_b);
            if (i + 4 == cur_end) {
                flush_full_seg_avx2(accum_a, vor_a, vsum_a);
                flush_full_seg_avx2(accum_b, vor_b, vsum_b);
                flushed_i = i + 4;
                cur_end += 128;
            }
        }
        int const leftover = n_vec - flushed_i;
        if (leftover > 0) {
            add_partial_full_avx2(accum_a, vor_a, vsum_a, leftover);
            add_partial_full_avx2(accum_b, vor_b, vsum_b, leftover);
        }
        if (_mm256_testz_si256(vovf_a, vovf_a) == 0) ok_a = false;
        if (_mm256_testz_si256(vovf_b, vovf_b) == 0) ok_b = false;
    }

    template <bool HasClamp>
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((target("avx2")))
#endif
    void lpc_fwd_full_bits_i32_pair_avx2(const int32_t *__restrict hist_x32, const int64_t *__restrict raw_x, int n_vec,
                                         const int32_t *__restrict ca, const int32_t *__restrict cb, int P_max,
                                         int qbits, int dshift, const RangeClamp &clamp, FullBitsAccum &accum_a,
                                         FullBitsAccum &accum_b, bool &ok_a, bool &ok_b) noexcept {
        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        __m256i const vbias = _mm256_set1_epi64x(bias);
        __m256i const vsign = _mm256_set1_epi64x(std::numeric_limits<int64_t>::min());
        __m256i const vsign_sh = _mm256_set1_epi64x((rshift > 0) ? (1LL << (63 - rshift)) : 0LL);
        __m256i const vclo = _mm256_set1_epi64x(clamp.lo);
        __m256i const vchi = _mm256_set1_epi64x(clamp.hi);
        __m256i const v_2p38 = _mm256_set1_epi64x(1LL << 38);
        __m256i const v_lim_xor = _mm256_set1_epi64x(static_cast<int64_t>((2ULL << 38) ^ 0x8000000000000000ULL));
        __m256i vovf_a = _mm256_setzero_si256(), vovf_b = _mm256_setzero_si256();
        __m256i vor_a = _mm256_setzero_si256(), vsum_a = _mm256_setzero_si256();
        __m256i vor_b = _mm256_setzero_si256(), vsum_b = _mm256_setzero_si256();
        int cur_end = 128 - accum_a.pos_in_seg;
        int flushed_i = 0;
        for (int i = 0; i < n_vec; i += 8) {
            const int32_t *__restrict r0 = hist_x32 + i;
            __m256i ae_a = vbias, ao_a = vbias;
            __m256i ae_b = vbias, ao_b = vbias;
            __m256i w0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0));
            int j = 0;
            for (; j + 1 < P_max; j += 2) {
                __m256i const o0 = _mm256_srli_epi64(w0, 32);
                __m256i const wn0 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(r0 + j + 2));
                __m256i const vca0 = _mm256_set1_epi32(ca[j]);
                ae_a = _mm256_add_epi64(ae_a, _mm256_mul_epi32(w0, vca0));
                ao_a = _mm256_add_epi64(ao_a, _mm256_mul_epi32(o0, vca0));
                __m256i const vcb0 = _mm256_set1_epi32(cb[j]);
                ae_b = _mm256_add_epi64(ae_b, _mm256_mul_epi32(w0, vcb0));
                ao_b = _mm256_add_epi64(ao_b, _mm256_mul_epi32(o0, vcb0));
                __m256i const vca1 = _mm256_set1_epi32(ca[j + 1]);
                ae_a = _mm256_add_epi64(ae_a, _mm256_mul_epi32(o0, vca1));
                ao_a = _mm256_add_epi64(ao_a, _mm256_mul_epi32(wn0, vca1));
                __m256i const vcb1 = _mm256_set1_epi32(cb[j + 1]);
                ae_b = _mm256_add_epi64(ae_b, _mm256_mul_epi32(o0, vcb1));
                ao_b = _mm256_add_epi64(ao_b, _mm256_mul_epi32(wn0, vcb1));
                w0 = wn0;
            }
            if (j < P_max) {
                __m256i const o0 = _mm256_srli_epi64(w0, 32);
                __m256i const vca = _mm256_set1_epi32(ca[j]);
                ae_a = _mm256_add_epi64(ae_a, _mm256_mul_epi32(w0, vca));
                ao_a = _mm256_add_epi64(ao_a, _mm256_mul_epi32(o0, vca));
                __m256i const vcb = _mm256_set1_epi32(cb[j]);
                ae_b = _mm256_add_epi64(ae_b, _mm256_mul_epi32(w0, vcb));
                ao_b = _mm256_add_epi64(ao_b, _mm256_mul_epi32(o0, vcb));
            }
            emit_pair8_accum_avx2<HasClamp>(ae_a, ao_a, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38,
                                            v_lim_xor, vovf_a, vor_a, vsum_a);
            emit_pair8_accum_avx2<HasClamp>(ae_b, ao_b, raw_x + i, rshift, vsign, vsign_sh, vclo, vchi, v_2p38,
                                            v_lim_xor, vovf_b, vor_b, vsum_b);
            if (i + 8 == cur_end) {
                flush_full_seg_avx2(accum_a, vor_a, vsum_a);
                flush_full_seg_avx2(accum_b, vor_b, vsum_b);
                flushed_i = i + 8;
                cur_end += 128;
            }
        }
        int const leftover = n_vec - flushed_i;
        if (leftover > 0) {
            add_partial_full_avx2(accum_a, vor_a, vsum_a, leftover);
            add_partial_full_avx2(accum_b, vor_b, vsum_b, leftover);
        }
        if (_mm256_testz_si256(vovf_a, vovf_a) == 0) ok_a = false;
        if (_mm256_testz_si256(vovf_b, vovf_b) == 0) ok_b = false;
    }
#endif // TAK_X86_SIMD

    namespace {
        bool eval_expanded_lpc_fwd_full_bits_pre(const int64_t *full_x, int pos, int sf_len, const ExpandedLpc &lpc,
                                                 int dshift, const RangeClamp &clamp, const PreparedLpcInput *prep,
                                                 const int64_t *pre_r, int pre_r_len, double &bits_out) {
            if (sf_len <= 0) {
                bits_out = 0.0;
                return true;
            }
            int const P = lpc.order;
            if (P == 0) {
                bits_out = rans::estimate_residual_bits(full_x + pos, sf_len);
                return true;
            }
#if TAK_X86_SIMD
            if (lpc.sum_abs > 0 && prep != nullptr && prep->dshift == dshift && pos + sf_len <= prep->end &&
                takx::simd::cpu_supports_avx2()) {
                int const mode = ((lpc.fits_c_split || lpc.fits_i16) && prep->has_i16)
                                     ? 1
                                     : ((prep->max_ab <= 2147483647LL &&
                                         static_cast<uint64_t>(prep->max_ab) <=
                                             (uint64_t{1} << 60) / static_cast<uint64_t>(lpc.sum_abs) &&
                                         prep->has_split12 && split12_faster_than_i32(lpc))
                                            ? 4
                                            : ((prep->max_ab <= 2147483647LL &&
                                                static_cast<uint64_t>(prep->max_ab) <=
                                                    (uint64_t{1} << 61) / static_cast<uint64_t>(lpc.sum_abs) &&
                                                !(lpc.fits_i16 && prep->has_split15 && P >= 16 && lpc.n_ovf * 3 <= P))
                                                   ? 3
                                                   : 0));
                if (mode != 0) {
                    int const step = (mode == 3) ? 16 : 8;
                    int const min_k = std::max(0, std::max(P - pos, prep->base + P - pos));
                    int const k_start = std::min(sf_len, (min_k + step - 1) & ~(step - 1));
                    FullBitsAccum accum{};
                    accum.total_len = sf_len;
                    if (k_start > 0 && !eval_lpc_full_scalar_range(full_x, pos, 0, k_start, lpc, dshift, clamp, accum,
                                                                   prep, pre_r, pre_r_len)) {
                        return false;
                    }
                    int const n_vec = (sf_len - k_start) & ~(step - 1);
                    if (n_vec > 0) {
                        int const steady_gi = pos + k_start;
                        size_t const off = static_cast<size_t>(steady_gi - P - prep->base);
                        int32_t const max_ab_i32 = static_cast<int32_t>(std::max<int64_t>(1, prep->max_ab));
                        bool ok_vec = false;
                        if (mode == 1) {
                            ok_vec =
                                clamp.active
                                    ? lpc_fwd_full_bits_i16_avx2<true>(prep->x16.data() + off, full_x + steady_gi,
                                                                       n_vec, lpc, dshift, clamp, accum, max_ab_i32)
                                    : lpc_fwd_full_bits_i16_avx2<false>(prep->x16.data() + off, full_x + steady_gi,
                                                                        n_vec, lpc, dshift, clamp, accum, max_ab_i32);
                        } else if (mode == 4) {
                            ok_vec = clamp.active
                                         ? lpc_fwd_full_bits_split12_avx2<true>(
                                               prep->x16_hi.data() + off, prep->x16_lo.data() + off, full_x + steady_gi,
                                               n_vec, lpc, dshift, clamp, prep->max_hi, accum)
                                         : lpc_fwd_full_bits_split12_avx2<false>(
                                               prep->x16_hi.data() + off, prep->x16_lo.data() + off, full_x + steady_gi,
                                               n_vec, lpc, dshift, clamp, prep->max_hi, accum);
                        } else {
                            ok_vec = clamp.active
                                         ? lpc_fwd_full_bits_i32_avx2<true>(prep->x32.data() + off, full_x + steady_gi,
                                                                            n_vec, lpc, dshift, clamp, accum)
                                         : lpc_fwd_full_bits_i32_avx2<false>(prep->x32.data() + off, full_x + steady_gi,
                                                                             n_vec, lpc, dshift, clamp, accum);
                        }
                        if (!ok_vec) return false;
                    }
                    if (k_start + n_vec < sf_len && !eval_lpc_full_scalar_range(full_x, pos, k_start + n_vec, sf_len,
                                                                                lpc, dshift, clamp, accum, prep)) {
                        return false;
                    }
                    bits_out = accum.finish_bits();
                    return true;
                }
            }
#else
            (void)pre_r;
            (void)pre_r_len;
#endif
            thread_local std::vector<int64_t> tl_full_buf;
            size_t const need = static_cast<size_t>(sf_len);
            if (tl_full_buf.size() < need) tl_full_buf.resize(need);
            if (!apply_expanded_lpc_fwd_at(full_x, pos, sf_len, lpc, dshift, clamp, tl_full_buf.data(), prep)) {
                return false;
            }
            bits_out = rans::estimate_residual_bits(tl_full_buf.data(), sf_len);
            return true;
        }
    } // namespace

    bool eval_expanded_lpc_fwd_full_bits(const int64_t *full_x, int pos, int sf_len, const ExpandedLpc &lpc, int dshift,
                                         const RangeClamp &clamp, const PreparedLpcInput *prep, double &bits_out) {
        return eval_expanded_lpc_fwd_full_bits_pre(full_x, pos, sf_len, lpc, dshift, clamp, prep, nullptr, 0, bits_out);
    }

    namespace {
        void eval_expanded_lpc_fwd_full_bits_pair_pre(const int64_t *full_x, int pos, int sf_len,
                                                      const ExpandedLpc &lpc_a, const ExpandedLpc &lpc_b, int dshift,
                                                      const RangeClamp &clamp, const PreparedLpcInput *prep,
                                                      const int64_t *pre_r, int pre_r_len, bool &ok_a,
                                                      double &bits_a_out, bool &ok_b, double &bits_b_out) {
            if (sf_len <= 0) {
                ok_a = true;
                ok_b = true;
                bits_a_out = 0.0;
                bits_b_out = 0.0;
                return;
            }
#if TAK_X86_SIMD
            int const P_a = lpc_a.order;
            int const P_b = lpc_b.order;
            int const P_min = std::min(P_a, P_b);
            int const P_max = std::max(P_a, P_b);
            if (P_a > 0 && P_b > 0 && P_max <= kMaxLpcOrder && lpc_a.qbits == lpc_b.qbits && lpc_a.sum_abs > 0 &&
                lpc_b.sum_abs > 0 && prep != nullptr && prep->dshift == dshift && pos + sf_len <= prep->end &&
                takx::simd::cpu_supports_avx2()) {
                bool const same_ord = (P_a == P_b);
                bool const same_ppad = (((P_a + 15) & ~15) == ((P_b + 15) & ~15));
                int32_t const max_ab_chk = static_cast<int32_t>(std::max<int64_t>(1, prep->max_ab));
                bool const use_split_a = lpc_a.fits_c_split;
                bool const use_split_b = lpc_b.fits_c_split;
                uint16_t const hm_a = use_split_a ? lpc_a.c_hi_blk_mask : uint16_t{0u};
                uint16_t const hm_b = use_split_b ? lpc_b.c_hi_blk_mask : uint16_t{0u};
                int64_t const sum_a16 = use_split_a ? lpc_a.sum_abs_clo16 : lpc_a.sum_abs_c16;
                int64_t const sum_b16 = use_split_b ? lpc_b.sum_abs_clo16 : lpc_b.sum_abs_c16;
                bool const fit_a16 = (static_cast<int64_t>(max_ab_chk) * sum_a16 <= 2140000000LL);
                bool const fit_b16 = (static_cast<int64_t>(max_ab_chk) * sum_b16 <= 2140000000LL);
                bool const i16_pair_ok =
                    same_ppad && prep->has_i16 && (use_split_a || lpc_a.fits_i16) && (use_split_b || lpc_b.fits_i16) &&
                    (same_ord
                         ? (((use_split_a ? lpc_a.n_clo_lane_chunks : lpc_a.n_lane_chunks) == 1 ||
                             static_cast<int64_t>(max_ab_chk) *
                                     (use_split_a ? lpc_a.max_lane_sum_clo16 : lpc_a.sum_abs_c16) <=
                                 2140000000LL) &&
                            ((use_split_b ? lpc_b.n_clo_lane_chunks : lpc_b.n_lane_chunks) == 1 ||
                             static_cast<int64_t>(max_ab_chk) *
                                     (use_split_b ? lpc_b.max_lane_sum_clo16 : lpc_b.sum_abs_c16) <=
                                 2140000000LL))
                         : (hm_a == 0u && hm_b == 0u && lpc_a.n_ovf == 0 && lpc_b.n_ovf == 0 && fit_a16 && fit_b16));
                bool const hi_fit_a = (static_cast<int64_t>(prep->max_hi) * lpc_a.sum_abs_clo16 <= 2140000000LL);
                bool const hi_fit_b = (static_cast<int64_t>(prep->max_hi) * lpc_b.sum_abs_clo16 <= 2140000000LL);
                bool const lo_fit_a = (2048LL * lpc_a.sum_abs_clo16 <= 2140000000LL);
                bool const lo_fit_b = (2048LL * lpc_b.sum_abs_clo16 <= 2140000000LL);
                bool const s12_pair_ok =
                    same_ppad && !i16_pair_ok && prep->has_split12 && split12_faster_than_i32(lpc_a) &&
                    split12_faster_than_i32(lpc_b) && prep->max_ab <= 2147483647LL &&
                    static_cast<uint64_t>(prep->max_ab) <= (uint64_t{1} << 60) / static_cast<uint64_t>(lpc_a.sum_abs) &&
                    static_cast<uint64_t>(prep->max_ab) <= (uint64_t{1} << 60) / static_cast<uint64_t>(lpc_b.sum_abs) &&
                    (same_ord ? ((lpc_a.n_clo_lane_chunks == 1 ||
                                  (static_cast<int64_t>(prep->max_hi) * lpc_a.max_lane_sum_clo16 <= 2140000000LL &&
                                   2048LL * lpc_a.max_lane_sum_clo16 <= 2140000000LL)) &&
                                 (lpc_b.n_clo_lane_chunks == 1 ||
                                  (static_cast<int64_t>(prep->max_hi) * lpc_b.max_lane_sum_clo16 <= 2140000000LL &&
                                   2048LL * lpc_b.max_lane_sum_clo16 <= 2140000000LL)))
                              : (hm_a == 0u && hm_b == 0u && hi_fit_a && hi_fit_b && lo_fit_a && lo_fit_b));
                bool const i32_pair_ok =
                    !i16_pair_ok && !s12_pair_ok && (4 * P_min >= 3 * P_max) && prep->max_ab <= 2147483647LL &&
                    static_cast<uint64_t>(prep->max_ab) <= (uint64_t{1} << 61) / static_cast<uint64_t>(lpc_a.sum_abs) &&
                    static_cast<uint64_t>(prep->max_ab) <= (uint64_t{1} << 61) / static_cast<uint64_t>(lpc_b.sum_abs);
                if (i16_pair_ok || s12_pair_ok || i32_pair_ok) {
                    alignas(32) int16_t fa16_pad[256];
                    alignas(32) int16_t fb16_pad[256];
                    alignas(32) int32_t ca32_pad[kMaxLpcOrder];
                    alignas(32) int32_t cb32_pad[kMaxLpcOrder];
                    const int16_t *fa16 = nullptr;
                    const int16_t *fb16 = nullptr;
                    const int32_t *ca32 = nullptr;
                    const int32_t *cb32 = nullptr;
                    if (i16_pair_ok || s12_pair_ok) {
                        const int16_t *src_a =
                            (s12_pair_ok || use_split_a) ? lpc_a.c_lo16.data() : lpc_a.c_rev16.data();
                        const int16_t *src_b =
                            (s12_pair_ok || use_split_b) ? lpc_b.c_lo16.data() : lpc_b.c_rev16.data();
                        if (same_ord) {
                            fa16 = src_a;
                            fb16 = src_b;
                        } else {
                            int const p_pad = (P_max + 15) & ~15;
                            int const d_a = P_max - P_a;
                            int const d_b = P_max - P_b;
                            std::memset(fa16_pad, 0, static_cast<size_t>(p_pad) * sizeof(int16_t));
                            std::memset(fb16_pad, 0, static_cast<size_t>(p_pad) * sizeof(int16_t));
                            std::memcpy(fa16_pad + d_a, src_a, static_cast<size_t>(P_a) * sizeof(int16_t));
                            std::memcpy(fb16_pad + d_b, src_b, static_cast<size_t>(P_b) * sizeof(int16_t));
                            fa16 = fa16_pad;
                            fb16 = fb16_pad;
                        }
                    } else {
                        if (same_ord) {
                            ca32 = lpc_a.c_rev32.data();
                            cb32 = lpc_b.c_rev32.data();
                        } else {
                            int const d_a = P_max - P_a;
                            int const d_b = P_max - P_b;
                            std::memset(ca32_pad, 0, static_cast<size_t>(P_max) * sizeof(int32_t));
                            std::memset(cb32_pad, 0, static_cast<size_t>(P_max) * sizeof(int32_t));
                            std::memcpy(ca32_pad + d_a, lpc_a.c_rev32.data(),
                                        static_cast<size_t>(P_a) * sizeof(int32_t));
                            std::memcpy(cb32_pad + d_b, lpc_b.c_rev32.data(),
                                        static_cast<size_t>(P_b) * sizeof(int32_t));
                            ca32 = ca32_pad;
                            cb32 = cb32_pad;
                        }
                    }
                    int const step = i32_pair_ok ? 8 : 4;
                    int const min_k = std::max(0, std::max(P_max - pos, prep->base + P_max - pos));
                    int const k_start = std::min(sf_len, (min_k + step - 1) & ~(step - 1));
                    FullBitsAccum accum_a{};
                    FullBitsAccum accum_b{};
                    accum_a.total_len = sf_len;
                    accum_b.total_len = sf_len;
                    ok_a = true;
                    ok_b = true;
                    if (k_start > 0) {
                        eval_lpc_full_scalar_range_pair(full_x, pos, 0, k_start, lpc_a, lpc_b, dshift, clamp, accum_a,
                                                        accum_b, ok_a, ok_b, prep, pre_r, pre_r_len);
                    }
                    int const n_vec = (sf_len - k_start) & ~(step - 1);
                    if (n_vec > 0 && ok_a != ok_b) {
                        if (ok_a) {
                            ok_a = eval_expanded_lpc_fwd_full_bits_pre(full_x, pos, sf_len, lpc_a, dshift, clamp, prep,
                                                                       pre_r, pre_r_len, bits_a_out);
                        }
                        if (ok_b) {
                            ok_b = eval_expanded_lpc_fwd_full_bits_pre(full_x, pos, sf_len, lpc_b, dshift, clamp, prep,
                                                                       pre_r, pre_r_len, bits_b_out);
                        }
                        return;
                    }
                    bool const ran_pair = (n_vec > 0 && ok_a && ok_b);
                    if (ran_pair) {
                        int const steady_gi = pos + k_start;
                        size_t const off = static_cast<size_t>(steady_gi - P_max - prep->base);
                        if (i16_pair_ok) {
                            if (clamp.active) {
                                lpc_fwd_full_bits_i16_pair_avx2<true>(
                                    prep->x16.data() + off, full_x + steady_gi, n_vec, lpc_a, lpc_b, fa16, fb16, P_max,
                                    same_ord ? hm_a : uint16_t{0u}, same_ord ? hm_b : uint16_t{0u}, fit_a16, fit_b16,
                                    same_ord, dshift, clamp, max_ab_chk, accum_a, accum_b, ok_a, ok_b);
                            } else {
                                lpc_fwd_full_bits_i16_pair_avx2<false>(
                                    prep->x16.data() + off, full_x + steady_gi, n_vec, lpc_a, lpc_b, fa16, fb16, P_max,
                                    same_ord ? hm_a : uint16_t{0u}, same_ord ? hm_b : uint16_t{0u}, fit_a16, fit_b16,
                                    same_ord, dshift, clamp, max_ab_chk, accum_a, accum_b, ok_a, ok_b);
                            }
                        } else if (s12_pair_ok) {
                            if (clamp.active) {
                                lpc_fwd_full_bits_split12_pair_avx2<true>(
                                    prep->x16_hi.data() + off, prep->x16_lo.data() + off, full_x + steady_gi, n_vec,
                                    lpc_a, lpc_b, fa16, fb16, P_max, same_ord ? hm_a : uint16_t{0u},
                                    same_ord ? hm_b : uint16_t{0u}, hi_fit_a, hi_fit_b, lo_fit_a, lo_fit_b, dshift,
                                    clamp, prep->max_hi, accum_a, accum_b, ok_a, ok_b);
                            } else {
                                lpc_fwd_full_bits_split12_pair_avx2<false>(
                                    prep->x16_hi.data() + off, prep->x16_lo.data() + off, full_x + steady_gi, n_vec,
                                    lpc_a, lpc_b, fa16, fb16, P_max, same_ord ? hm_a : uint16_t{0u},
                                    same_ord ? hm_b : uint16_t{0u}, hi_fit_a, hi_fit_b, lo_fit_a, lo_fit_b, dshift,
                                    clamp, prep->max_hi, accum_a, accum_b, ok_a, ok_b);
                            }
                        } else {
                            if (clamp.active) {
                                lpc_fwd_full_bits_i32_pair_avx2<true>(prep->x32.data() + off, full_x + steady_gi, n_vec,
                                                                      ca32, cb32, P_max, lpc_a.qbits, dshift, clamp,
                                                                      accum_a, accum_b, ok_a, ok_b);
                            } else {
                                lpc_fwd_full_bits_i32_pair_avx2<false>(prep->x32.data() + off, full_x + steady_gi,
                                                                       n_vec, ca32, cb32, P_max, lpc_a.qbits, dshift,
                                                                       clamp, accum_a, accum_b, ok_a, ok_b);
                            }
                        }
                    }
                    int const tail_start = ran_pair ? (k_start + n_vec) : k_start;
                    if (tail_start < sf_len) {
                        if (ok_a) {
                            ok_a = eval_lpc_full_scalar_range(full_x, pos, tail_start, sf_len, lpc_a, dshift, clamp,
                                                              accum_a, prep);
                        }
                        if (ok_b) {
                            ok_b = eval_lpc_full_scalar_range(full_x, pos, tail_start, sf_len, lpc_b, dshift, clamp,
                                                              accum_b, prep);
                        }
                    }
                    if (ok_a) bits_a_out = accum_a.finish_bits();
                    if (ok_b) bits_b_out = accum_b.finish_bits();
                    return;
                }
            }
#else
            (void)pre_r;
            (void)pre_r_len;
#endif
            ok_a = eval_expanded_lpc_fwd_full_bits(full_x, pos, sf_len, lpc_a, dshift, clamp, prep, bits_a_out);
            ok_b = eval_expanded_lpc_fwd_full_bits(full_x, pos, sf_len, lpc_b, dshift, clamp, prep, bits_b_out);
        }
    } // namespace

    void eval_expanded_lpc_fwd_full_bits_pair(const int64_t *full_x, int pos, int sf_len, const ExpandedLpc &lpc_a,
                                              const ExpandedLpc &lpc_b, int dshift, const RangeClamp &clamp,
                                              const PreparedLpcInput *prep, bool &ok_a, double &bits_a_out, bool &ok_b,
                                              double &bits_b_out) {
        eval_expanded_lpc_fwd_full_bits_pair_pre(full_x, pos, sf_len, lpc_a, lpc_b, dshift, clamp, prep, nullptr, 0,
                                                 ok_a, bits_a_out, ok_b, bits_b_out);
    }

    // =====================================================================
    // Closed-Loop Quantized Burg + IRLS + Windowed Levinson Estimators
    // =====================================================================
    void compute_closed_loop_burg_multi(const int64_t *x, int len, int max_order, uint8_t drive_grid,
                                        std::span<const uint8_t> out_grids, const double *weights,
                                        std::vector<std::vector<int32_t>> &qs_out, std::vector<double> *E_by_order_out,
                                        std::vector<double> *guide_err_out) {
        qs_out.assign(out_grids.size(), std::vector<int32_t>(static_cast<size_t>(std::max(0, max_order)), 0));
        if (E_by_order_out != nullptr) {
            E_by_order_out->assign(static_cast<size_t>(std::max(0, max_order)) + size_t{1}, 1e30);
        }
        if (len < 4 || max_order <= 0) return;

        thread_local std::vector<double> tl_fb;
        size_t const len_u = static_cast<size_t>(len);
        bool const exact_e = (E_by_order_out != nullptr);
        if (!exact_e) {
            size_t stride = (len_u + 7u) & ~size_t{7};
            if ((stride & 511u) < 32u || (stride & 511u) > 480u) stride += 64u;
            size_t const need = stride + len_u + 16u;
            if (tl_fb.size() < need) tl_fb.resize(need);
            size_t const raw_mod = (reinterpret_cast<uintptr_t>(tl_fb.data()) & uintptr_t{63}) >> 3;
            size_t const align_skip = (size_t{8} - raw_mod) & size_t{7};
            double *f = tl_fb.data() + align_skip;
            double *b = f + stride;

            double E0 = 0.0;
            double const x0 = static_cast<double>(x[0]);
            E0 += x0 * x0;
            for (int i = 0; i < len - 1; ++i) {
                double const v1 = static_cast<double>(x[i + 1]);
                double const v0 = static_cast<double>(x[i]);
                f[i] = v1;
                b[i] = v0;
                E0 += v1 * v1;
            }
            if (E0 <= 1e-12) return;

            double num = 0.0, den = 0.0;
            if (len - 1 > 2) {
                takx::simd::burg_dot_d_simd(f, b, weights != nullptr ? (weights + 1) : nullptr, len - 1, num, den);
            }

            int const snap_m = std::min(max_order - 1, 15);
            double guide_prefix[20]{};
            guide_prefix[0] = x0;
            for (int m = 0; m < max_order; ++m) {
                int const start = m + 1;
                int const n = len - start;
                if (n <= 2) break;
                if (den <= 1e-18 || !std::isfinite(den)) break;
                double const k = std::clamp(-2.0 * num / den, -0.99985, 0.99985);
                if (!std::isfinite(k)) break;

                for (size_t gi = 0; gi < out_grids.size(); ++gi) {
                    qs_out[gi][static_cast<size_t>(m)] = quant_parcor_code(m, k, out_grids[gi]);
                }
                int32_t const qc_drv = quant_parcor_code(m, k, drive_grid);
                double const k_q = std::clamp(static_cast<double>(dequant_parcor_q15(m, qc_drv, drive_grid)) / 32768.0,
                                              -0.9995, 0.9995);

                double f_sq = 0.0;
                double next_num = 0.0, next_den = 0.0;
                if (m + 1 < max_order && n - 1 > 2) {
                    const double *wp_next = weights != nullptr ? (weights + start + 1) : nullptr;
                    double fn0 = 0.0;
                    f_sq = takx::simd::burg_update_shift_and_dot_fast_d_simd(f, b, wp_next, n, k_q, fn0, next_num,
                                                                             next_den);
                    if (m <= snap_m) guide_prefix[m + 1] = fn0;
                    count_lpc_search_macs(4ULL * static_cast<uint64_t>(n));
                    if (guide_err_out != nullptr && m == snap_m) {
                        guide_err_out->resize(len_u);
                        double *gp = guide_err_out->data();
                        std::memcpy(gp, guide_prefix, static_cast<size_t>(snap_m + 2) * sizeof(double));
                        std::memcpy(gp + snap_m + 2, f, static_cast<size_t>(n - 1) * sizeof(double));
                    }
                    if (f_sq <= 2e-12 * static_cast<double>(n)) {
                        double exact_sq = fn0 * fn0;
                        for (int j = 0; j < n - 1; ++j) exact_sq += f[j] * f[j];
                        if (std::max(1e-12, exact_sq / static_cast<double>(n)) <= 1e-12) break;
                    }
                } else {
                    f_sq = takx::simd::burg_update_inplace_d_simd<false>(f, b, n, k_q);
                    count_lpc_search_macs(4ULL * static_cast<uint64_t>(n));
                    if (guide_err_out != nullptr && m == snap_m) {
                        guide_err_out->resize(len_u);
                        double *gp = guide_err_out->data();
                        std::memcpy(gp, guide_prefix, static_cast<size_t>(snap_m + 1) * sizeof(double));
                        std::memcpy(gp + snap_m + 1, f, static_cast<size_t>(n) * sizeof(double));
                    }
                    if (f_sq <= 2e-12 * static_cast<double>(n)) {
                        double exact_sq = 0.0;
                        for (int j = 0; j < n; ++j) exact_sq += f[j] * f[j];
                        if (std::max(1e-12, exact_sq / static_cast<double>(n)) <= 1e-12) break;
                    }
                }
                num = next_num;
                den = next_den;
            }
            return;
        }
        size_t stride = (len_u + 15u) & ~size_t{15};
        if ((stride & 511u) == 0u) stride += 16u;
        if (tl_fb.size() < stride + len_u) tl_fb.resize(stride + len_u);
        double *f = tl_fb.data();
        double *b = tl_fb.data() + stride;

        double E0 = 0.0;
        for (int i = 0; i < len; ++i) {
            double const v = static_cast<double>(x[i]);
            f[i] = v;
            b[i] = v;
            E0 += v * v;
        }
        if (E0 <= 1e-12) return;
        (*E_by_order_out)[0] = E0 / static_cast<double>(len);

        double num = 0.0, den = 0.0;
        if (len - 1 > 2) {
            takx::simd::burg_dot_d_simd(f + 1, b, weights != nullptr ? (weights + 1) : nullptr, len - 1, num, den);
        }

        int const snap_m = std::min(max_order - 1, 15);
        for (int m = 0; m < max_order; ++m) {
            int const start = m + 1;
            int const n = len - start;
            if (n <= 2) break;
            if (den <= 1e-18 || !std::isfinite(den)) break;
            double const k = std::clamp(-2.0 * num / den, -0.99985, 0.99985);
            if (!std::isfinite(k)) break;

            for (size_t gi = 0; gi < out_grids.size(); ++gi) {
                qs_out[gi][static_cast<size_t>(m)] = quant_parcor_code(m, k, out_grids[gi]);
            }
            int32_t const qc_drv = quant_parcor_code(m, k, drive_grid);
            double const k_q =
                std::clamp(static_cast<double>(dequant_parcor_q15(m, qc_drv, drive_grid)) / 32768.0, -0.9995, 0.9995);

            double f_sq = 0.0;
            double next_num = 0.0, next_den = 0.0;
            if (m + 1 < max_order && n - 1 > 2) {
                const double *wp_next = weights != nullptr ? (weights + start + 1) : nullptr;
                f_sq = takx::simd::burg_update_and_dot_inplace_d_simd<true>(f + start, b, wp_next, n, k_q, next_num,
                                                                            next_den);
            } else {
                f_sq = takx::simd::burg_update_inplace_d_simd<true>(f + start, b, n, k_q);
            }
            num = next_num;
            den = next_den;
            count_lpc_search_macs(4ULL * static_cast<uint64_t>(n));
            if (guide_err_out != nullptr && m == snap_m) {
                guide_err_out->assign(f, f + len_u);
            }
            double const cur_e = std::max(1e-12, f_sq / static_cast<double>(n));
            (*E_by_order_out)[static_cast<size_t>(m) + size_t{1}] = cur_e;
            if (cur_e <= 1e-12) break;
        }
    }

    void compute_closed_loop_burg_multi(const int64_t *x, int len, int max_order, uint8_t drive_grid,
                                        std::span<const uint8_t> out_grids, const double *weights,
                                        std::vector<std::vector<int32_t>> &qs_out, std::vector<double> &E_by_order,
                                        std::vector<double> *guide_err_out) {
        compute_closed_loop_burg_multi(x, len, max_order, drive_grid, out_grids, weights, qs_out, &E_by_order,
                                       guide_err_out);
    }

    void compute_closed_loop_burg(const int64_t *x, int len, int max_order, uint8_t grid_mode, const double *weights,
                                  std::vector<int32_t> &q_out, std::vector<double> *E_by_order_out,
                                  std::vector<double> *guide_err_out) {
        std::vector<std::vector<int32_t>> qs;
        std::array<uint8_t, 1> const g{grid_mode};
        compute_closed_loop_burg_multi(x, len, max_order, grid_mode, g, weights, qs, E_by_order_out, guide_err_out);
        q_out = std::move(qs[0]);
    }

    void compute_closed_loop_burg(const int64_t *x, int len, int max_order, uint8_t grid_mode, const double *weights,
                                  std::vector<int32_t> &q_out, std::vector<double> &E_by_order,
                                  std::vector<double> *guide_err_out) {
        compute_closed_loop_burg(x, len, max_order, grid_mode, weights, q_out, &E_by_order, guide_err_out);
    }

    namespace {
        struct FftTwiddleTable {
            std::vector<double> cos_m;
            std::vector<double> sin_m;
            std::vector<int> bitrev;
            std::vector<std::pair<int, int>> bitrev_pairs;
            // Contiguous per-stage twiddles packed at offset `half - 1` for `half = 1, 2, ..., N/2`.
            std::vector<double> stage_cos;
            std::vector<double> stage_sin;
        };

        FftTwiddleTable build_fft_twiddles(int M) {
            int const N = M / 2;
            FftTwiddleTable t;
            t.cos_m.resize(static_cast<size_t>(N));
            t.sin_m.resize(static_cast<size_t>(N));
            double const two_pi_over_m = (2.0 * takx::det::kPi) / static_cast<double>(M);
            for (int k = 0; k < N; ++k) {
                double const ang = two_pi_over_m * static_cast<double>(k);
                t.cos_m[static_cast<size_t>(k)] = takx::det::det_cos(ang);
                t.sin_m[static_cast<size_t>(k)] = takx::det::det_sin(ang);
            }
            t.bitrev.resize(static_cast<size_t>(N), 0);
            t.bitrev_pairs.reserve(static_cast<size_t>(N / 2));
            int j = 0;
            for (int i = 1; i < N; ++i) {
                int bit = N >> 1;
                while ((j & bit) != 0) {
                    j ^= bit;
                    bit >>= 1;
                }
                j ^= bit;
                t.bitrev[static_cast<size_t>(i)] = j;
                if (i < j) t.bitrev_pairs.emplace_back(i, j);
            }
            t.stage_cos.resize(static_cast<size_t>(N));
            t.stage_sin.resize(static_cast<size_t>(N));
            for (int len = 2; len <= N; len <<= 1) {
                int const half = len >> 1;
                int const tw_step = M / len;
                int const off = half - 1;
                for (int k = 0; k < half; ++k) {
                    size_t const tw_idx = static_cast<size_t>(k) * static_cast<size_t>(tw_step);
                    size_t const st_idx = static_cast<size_t>(off) + static_cast<size_t>(k);
                    t.stage_cos[st_idx] = t.cos_m[tw_idx];
                    t.stage_sin[st_idx] = t.sin_m[tw_idx];
                }
            }
            return t;
        }

        const FftTwiddleTable &get_fft_twiddles(int log2_m) {
            switch (log2_m) {
            case 4: {
                static const FftTwiddleTable t = build_fft_twiddles(16);
                return t;
            }
            case 5: {
                static const FftTwiddleTable t = build_fft_twiddles(32);
                return t;
            }
            case 6: {
                static const FftTwiddleTable t = build_fft_twiddles(64);
                return t;
            }
            case 7: {
                static const FftTwiddleTable t = build_fft_twiddles(128);
                return t;
            }
            case 8: {
                static const FftTwiddleTable t = build_fft_twiddles(256);
                return t;
            }
            case 9: {
                static const FftTwiddleTable t = build_fft_twiddles(512);
                return t;
            }
            case 10: {
                static const FftTwiddleTable t = build_fft_twiddles(1024);
                return t;
            }
            case 11: {
                static const FftTwiddleTable t = build_fft_twiddles(2048);
                return t;
            }
            case 12: {
                static const FftTwiddleTable t = build_fft_twiddles(4096);
                return t;
            }
            case 13: {
                static const FftTwiddleTable t = build_fft_twiddles(8192);
                return t;
            }
            case 14: {
                static const FftTwiddleTable t = build_fft_twiddles(16384);
                return t;
            }
            case 15: {
                static const FftTwiddleTable t = build_fft_twiddles(32768);
                return t;
            }
            case 16: {
                static const FftTwiddleTable t = build_fft_twiddles(65536);
                return t;
            }
            case 17: {
                static const FftTwiddleTable t = build_fft_twiddles(131072);
                return t;
            }
            default: {
                static const FftTwiddleTable t = build_fft_twiddles(262144);
                return t;
            }
            }
        }

#if TAK_X86_SIMD
        template <bool Inverse>
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void radix2_fft_stage_avx2(double *__restrict re, double *__restrict im, int N, int len,
                                   const double *__restrict sc, const double *__restrict ss) noexcept {
            int const half = len >> 1;
            __m256d const vsign = _mm256_set1_pd(-0.0);
            for (int i = 0; i < N; i += len) {
                double *__restrict r1 = re + i;
                double *__restrict i1 = im + i;
                double *__restrict r2 = r1 + half;
                double *__restrict i2 = i1 + half;
                for (int k = 0; k < half; k += 4) {
                    __m256d const wr = _mm256_loadu_pd(sc + k);
                    __m256d const ws = _mm256_loadu_pd(ss + k);
                    __m256d const wi = Inverse ? ws : _mm256_xor_pd(ws, vsign);
                    __m256d const ur = _mm256_loadu_pd(r1 + k);
                    __m256d const ui = _mm256_loadu_pd(i1 + k);
                    __m256d const ar = _mm256_loadu_pd(r2 + k);
                    __m256d const ai = _mm256_loadu_pd(i2 + k);
                    __m256d const vr = _mm256_sub_pd(_mm256_mul_pd(ar, wr), _mm256_mul_pd(ai, wi));
                    __m256d const vi = _mm256_add_pd(_mm256_mul_pd(ar, wi), _mm256_mul_pd(ai, wr));
                    _mm256_storeu_pd(r1 + k, _mm256_add_pd(ur, vr));
                    _mm256_storeu_pd(i1 + k, _mm256_add_pd(ui, vi));
                    _mm256_storeu_pd(r2 + k, _mm256_sub_pd(ur, vr));
                    _mm256_storeu_pd(i2 + k, _mm256_sub_pd(ui, vi));
                }
            }
        }
#elif TAK_ARM_NEON
        template <bool Inverse>
        void radix2_fft_stage_neon(double *__restrict re, double *__restrict im, int N, int len,
                                   const double *__restrict sc, const double *__restrict ss) noexcept {
            int const half = len >> 1;
            for (int i = 0; i < N; i += len) {
                double *__restrict r1 = re + i;
                double *__restrict i1 = im + i;
                double *__restrict r2 = r1 + half;
                double *__restrict i2 = i1 + half;
                for (int k = 0; k < half; k += 2) {
                    float64x2_t const wr = vld1q_f64(sc + k);
                    float64x2_t const ws = vld1q_f64(ss + k);
                    float64x2_t const wi = Inverse ? ws : vnegq_f64(ws);
                    float64x2_t const ur = vld1q_f64(r1 + k);
                    float64x2_t const ui = vld1q_f64(i1 + k);
                    float64x2_t const ar = vld1q_f64(r2 + k);
                    float64x2_t const ai = vld1q_f64(i2 + k);
                    float64x2_t const vr = vsubq_f64(vmulq_f64(ar, wr), vmulq_f64(ai, wi));
                    float64x2_t const vi = vaddq_f64(vmulq_f64(ar, wi), vmulq_f64(ai, wr));
                    vst1q_f64(r1 + k, vaddq_f64(ur, vr));
                    vst1q_f64(i1 + k, vaddq_f64(ui, vi));
                    vst1q_f64(r2 + k, vsubq_f64(ur, vr));
                    vst1q_f64(i2 + k, vsubq_f64(ui, vi));
                }
            }
        }
#endif

#if TAK_X86_SIMD
        template <bool Inverse>
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void radix2_fft_stage_len2_avx2(double *__restrict re, double *__restrict im, int N, double wr,
                                        double ws) noexcept {
            double const wi = Inverse ? ws : -ws;
            __m256d const vwr = _mm256_set1_pd(wr);
            __m256d const vwi = _mm256_set1_pd(wi);
            for (int i = 0; i < N; i += 8) {
                __m256d const r0 = _mm256_loadu_pd(re + i);
                __m256d const r1 = _mm256_loadu_pd(re + i + 4);
                __m256d const i0 = _mm256_loadu_pd(im + i);
                __m256d const i1 = _mm256_loadu_pd(im + i + 4);
                __m256d const ur = _mm256_permute4x64_pd(_mm256_unpacklo_pd(r0, r1), 0xD8);
                __m256d const ar = _mm256_permute4x64_pd(_mm256_unpackhi_pd(r0, r1), 0xD8);
                __m256d const ui = _mm256_permute4x64_pd(_mm256_unpacklo_pd(i0, i1), 0xD8);
                __m256d const ai = _mm256_permute4x64_pd(_mm256_unpackhi_pd(i0, i1), 0xD8);
                __m256d const vr = _mm256_sub_pd(_mm256_mul_pd(ar, vwr), _mm256_mul_pd(ai, vwi));
                __m256d const vi = _mm256_add_pd(_mm256_mul_pd(ar, vwi), _mm256_mul_pd(ai, vwr));
                __m256d const or1 = _mm256_add_pd(ur, vr);
                __m256d const or2 = _mm256_sub_pd(ur, vr);
                __m256d const oi1 = _mm256_add_pd(ui, vi);
                __m256d const oi2 = _mm256_sub_pd(ui, vi);
                __m256d const tr0 = _mm256_permute4x64_pd(or1, 0xD8);
                __m256d const tr1 = _mm256_permute4x64_pd(or2, 0xD8);
                __m256d const ti0 = _mm256_permute4x64_pd(oi1, 0xD8);
                __m256d const ti1 = _mm256_permute4x64_pd(oi2, 0xD8);
                _mm256_storeu_pd(re + i, _mm256_unpacklo_pd(tr0, tr1));
                _mm256_storeu_pd(re + i + 4, _mm256_unpackhi_pd(tr0, tr1));
                _mm256_storeu_pd(im + i, _mm256_unpacklo_pd(ti0, ti1));
                _mm256_storeu_pd(im + i + 4, _mm256_unpackhi_pd(ti0, ti1));
            }
        }

        template <bool Inverse>
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void radix2_fft_stage_len4_avx2(double *__restrict re, double *__restrict im, int N, const double *sc,
                                        const double *ss) noexcept {
            __m256d const wr = _mm256_set_pd(sc[1], sc[0], sc[1], sc[0]);
            __m256d const ws = _mm256_set_pd(ss[1], ss[0], ss[1], ss[0]);
            __m256d const wi = Inverse ? ws : _mm256_xor_pd(ws, _mm256_set1_pd(-0.0));
            for (int i = 0; i < N; i += 8) {
                __m256d const r0 = _mm256_loadu_pd(re + i);
                __m256d const r1 = _mm256_loadu_pd(re + i + 4);
                __m256d const i0 = _mm256_loadu_pd(im + i);
                __m256d const i1 = _mm256_loadu_pd(im + i + 4);
                __m256d const ur = _mm256_permute2f128_pd(r0, r1, 0x20);
                __m256d const ar = _mm256_permute2f128_pd(r0, r1, 0x31);
                __m256d const ui = _mm256_permute2f128_pd(i0, i1, 0x20);
                __m256d const ai = _mm256_permute2f128_pd(i0, i1, 0x31);
                __m256d const vr = _mm256_sub_pd(_mm256_mul_pd(ar, wr), _mm256_mul_pd(ai, wi));
                __m256d const vi = _mm256_add_pd(_mm256_mul_pd(ar, wi), _mm256_mul_pd(ai, wr));
                __m256d const or1 = _mm256_add_pd(ur, vr);
                __m256d const or2 = _mm256_sub_pd(ur, vr);
                __m256d const oi1 = _mm256_add_pd(ui, vi);
                __m256d const oi2 = _mm256_sub_pd(ui, vi);
                _mm256_storeu_pd(re + i, _mm256_permute2f128_pd(or1, or2, 0x20));
                _mm256_storeu_pd(re + i + 4, _mm256_permute2f128_pd(or1, or2, 0x31));
                _mm256_storeu_pd(im + i, _mm256_permute2f128_pd(oi1, oi2, 0x20));
                _mm256_storeu_pd(im + i + 4, _mm256_permute2f128_pd(oi1, oi2, 0x31));
            }
        }

        template <bool Inverse>
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void radix2_fft_stage_len2_4_avx2(double *__restrict re, double *__restrict im, int N, double wr2, double ws2,
                                          const double *sc4, const double *ss4) noexcept {
            double const wi2 = Inverse ? ws2 : -ws2;
            __m256d const vwr2 = _mm256_set1_pd(wr2);
            __m256d const vwi2 = _mm256_set1_pd(wi2);
            __m256d const wr4 = _mm256_set_pd(sc4[1], sc4[0], sc4[1], sc4[0]);
            __m256d const ws4 = _mm256_set_pd(ss4[1], ss4[0], ss4[1], ss4[0]);
            __m256d const wi4 = Inverse ? ws4 : _mm256_xor_pd(ws4, _mm256_set1_pd(-0.0));
            for (int i = 0; i < N; i += 8) {
                __m256d const r0 = _mm256_loadu_pd(re + i);
                __m256d const r1 = _mm256_loadu_pd(re + i + 4);
                __m256d const i0 = _mm256_loadu_pd(im + i);
                __m256d const i1 = _mm256_loadu_pd(im + i + 4);
                __m256d const ur2 = _mm256_permute4x64_pd(_mm256_unpacklo_pd(r0, r1), 0xD8);
                __m256d const ar2 = _mm256_permute4x64_pd(_mm256_unpackhi_pd(r0, r1), 0xD8);
                __m256d const ui2 = _mm256_permute4x64_pd(_mm256_unpacklo_pd(i0, i1), 0xD8);
                __m256d const ai2 = _mm256_permute4x64_pd(_mm256_unpackhi_pd(i0, i1), 0xD8);
                __m256d const vr2 = _mm256_sub_pd(_mm256_mul_pd(ar2, vwr2), _mm256_mul_pd(ai2, vwi2));
                __m256d const vi2 = _mm256_add_pd(_mm256_mul_pd(ar2, vwi2), _mm256_mul_pd(ai2, vwr2));
                __m256d const tr0 = _mm256_permute4x64_pd(_mm256_add_pd(ur2, vr2), 0xD8);
                __m256d const tr1 = _mm256_permute4x64_pd(_mm256_sub_pd(ur2, vr2), 0xD8);
                __m256d const ti0 = _mm256_permute4x64_pd(_mm256_add_pd(ui2, vi2), 0xD8);
                __m256d const ti1 = _mm256_permute4x64_pd(_mm256_sub_pd(ui2, vi2), 0xD8);
                __m256d const sr0 = _mm256_unpacklo_pd(tr0, tr1);
                __m256d const sr1 = _mm256_unpackhi_pd(tr0, tr1);
                __m256d const si0 = _mm256_unpacklo_pd(ti0, ti1);
                __m256d const si1 = _mm256_unpackhi_pd(ti0, ti1);

                __m256d const ur4 = _mm256_permute2f128_pd(sr0, sr1, 0x20);
                __m256d const ar4 = _mm256_permute2f128_pd(sr0, sr1, 0x31);
                __m256d const ui4 = _mm256_permute2f128_pd(si0, si1, 0x20);
                __m256d const ai4 = _mm256_permute2f128_pd(si0, si1, 0x31);
                __m256d const vr4 = _mm256_sub_pd(_mm256_mul_pd(ar4, wr4), _mm256_mul_pd(ai4, wi4));
                __m256d const vi4 = _mm256_add_pd(_mm256_mul_pd(ar4, wi4), _mm256_mul_pd(ai4, wr4));
                __m256d const or1 = _mm256_add_pd(ur4, vr4);
                __m256d const or2 = _mm256_sub_pd(ur4, vr4);
                __m256d const oi1 = _mm256_add_pd(ui4, vi4);
                __m256d const oi2 = _mm256_sub_pd(ui4, vi4);
                _mm256_storeu_pd(re + i, _mm256_permute2f128_pd(or1, or2, 0x20));
                _mm256_storeu_pd(re + i + 4, _mm256_permute2f128_pd(or1, or2, 0x31));
                _mm256_storeu_pd(im + i, _mm256_permute2f128_pd(oi1, oi2, 0x20));
                _mm256_storeu_pd(im + i + 4, _mm256_permute2f128_pd(oi1, oi2, 0x31));
            }
        }

        template <bool Inverse>
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void radix2_fft_stage_pair_avx2(double *__restrict re, double *__restrict im, int N, int len1,
                                        const double *__restrict sc1, const double *__restrict ss1,
                                        const double *__restrict sc2, const double *__restrict ss2) noexcept {
            int const h1 = len1 >> 1;
            int const len2 = len1 << 1;
            __m256d const vsign = _mm256_set1_pd(-0.0);
            for (int i = 0; i < N; i += len2) {
                double *__restrict r0 = re + i;
                double *__restrict i0 = im + i;
                double *__restrict r1 = r0 + h1;
                double *__restrict i1 = i0 + h1;
                double *__restrict r2 = r0 + len1;
                double *__restrict i2 = i0 + len1;
                double *__restrict r3 = r2 + h1;
                double *__restrict i3 = i2 + h1;
                for (int k = 0; k < h1; k += 4) {
                    __m256d const wr1 = _mm256_loadu_pd(sc1 + k);
                    __m256d const ws1 = _mm256_loadu_pd(ss1 + k);
                    __m256d const wi1 = Inverse ? ws1 : _mm256_xor_pd(ws1, vsign);

                    __m256d const u0r = _mm256_loadu_pd(r0 + k);
                    __m256d const u0i = _mm256_loadu_pd(i0 + k);
                    __m256d const a0r = _mm256_loadu_pd(r1 + k);
                    __m256d const a0i = _mm256_loadu_pd(i1 + k);
                    __m256d const v0r = _mm256_sub_pd(_mm256_mul_pd(a0r, wr1), _mm256_mul_pd(a0i, wi1));
                    __m256d const v0i = _mm256_add_pd(_mm256_mul_pd(a0r, wi1), _mm256_mul_pd(a0i, wr1));
                    __m256d const t0r = _mm256_add_pd(u0r, v0r);
                    __m256d const t0i = _mm256_add_pd(u0i, v0i);
                    __m256d const t1r = _mm256_sub_pd(u0r, v0r);
                    __m256d const t1i = _mm256_sub_pd(u0i, v0i);

                    __m256d const u2r = _mm256_loadu_pd(r2 + k);
                    __m256d const u2i = _mm256_loadu_pd(i2 + k);
                    __m256d const a2r = _mm256_loadu_pd(r3 + k);
                    __m256d const a2i = _mm256_loadu_pd(i3 + k);
                    __m256d const v2r = _mm256_sub_pd(_mm256_mul_pd(a2r, wr1), _mm256_mul_pd(a2i, wi1));
                    __m256d const v2i = _mm256_add_pd(_mm256_mul_pd(a2r, wi1), _mm256_mul_pd(a2i, wr1));
                    __m256d const t2r = _mm256_add_pd(u2r, v2r);
                    __m256d const t2i = _mm256_add_pd(u2i, v2i);
                    __m256d const t3r = _mm256_sub_pd(u2r, v2r);
                    __m256d const t3i = _mm256_sub_pd(u2i, v2i);

                    __m256d const wr2a = _mm256_loadu_pd(sc2 + k);
                    __m256d const ws2a = _mm256_loadu_pd(ss2 + k);
                    __m256d const wi2a = Inverse ? ws2a : _mm256_xor_pd(ws2a, vsign);
                    __m256d const w0r = _mm256_sub_pd(_mm256_mul_pd(t2r, wr2a), _mm256_mul_pd(t2i, wi2a));
                    __m256d const w0i = _mm256_add_pd(_mm256_mul_pd(t2r, wi2a), _mm256_mul_pd(t2i, wr2a));
                    _mm256_storeu_pd(r0 + k, _mm256_add_pd(t0r, w0r));
                    _mm256_storeu_pd(i0 + k, _mm256_add_pd(t0i, w0i));
                    _mm256_storeu_pd(r2 + k, _mm256_sub_pd(t0r, w0r));
                    _mm256_storeu_pd(i2 + k, _mm256_sub_pd(t0i, w0i));

                    __m256d const wr2b = _mm256_loadu_pd(sc2 + k + h1);
                    __m256d const ws2b = _mm256_loadu_pd(ss2 + k + h1);
                    __m256d const wi2b = Inverse ? ws2b : _mm256_xor_pd(ws2b, vsign);
                    __m256d const w1r = _mm256_sub_pd(_mm256_mul_pd(t3r, wr2b), _mm256_mul_pd(t3i, wi2b));
                    __m256d const w1i = _mm256_add_pd(_mm256_mul_pd(t3r, wi2b), _mm256_mul_pd(t3i, wr2b));
                    _mm256_storeu_pd(r1 + k, _mm256_add_pd(t1r, w1r));
                    _mm256_storeu_pd(i1 + k, _mm256_add_pd(t1i, w1i));
                    _mm256_storeu_pd(r3 + k, _mm256_sub_pd(t1r, w1r));
                    _mm256_storeu_pd(i3 + k, _mm256_sub_pd(t1i, w1i));
                }
            }
        }

#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void fft_deinterleave_scale_avx2(const double *__restrict x, int pairs, double inv_scale, double *__restrict re,
                                         double *__restrict im) noexcept {
            __m256d const vinv = _mm256_set1_pd(inv_scale);
            int k = 0;
            for (; k + 3 < pairs; k += 4) {
                std::ptrdiff_t const k2 = static_cast<std::ptrdiff_t>(k) * 2;
                __m256d const v0 = _mm256_mul_pd(_mm256_loadu_pd(x + k2), vinv);
                __m256d const v1 = _mm256_mul_pd(_mm256_loadu_pd(x + k2 + 4), vinv);
                __m256d const vr = _mm256_permute4x64_pd(_mm256_unpacklo_pd(v0, v1), 0xD8);
                __m256d const vi = _mm256_permute4x64_pd(_mm256_unpackhi_pd(v0, v1), 0xD8);
                _mm256_storeu_pd(re + k, vr);
                _mm256_storeu_pd(im + k, vi);
            }
            for (; k < pairs; ++k) {
                std::ptrdiff_t const k2 = static_cast<std::ptrdiff_t>(k) * 2;
                re[k] = x[k2] * inv_scale;
                im[k] = x[k2 + 1] * inv_scale;
            }
        }

#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void fft_real_power_unpack_avx2(const double *__restrict re, const double *__restrict im, int N,
                                        const double *__restrict cos_m, const double *__restrict sin_m,
                                        double *__restrict P) noexcept {
            __m256d const vhalf = _mm256_set1_pd(0.5);
            __m256d const vneg = _mm256_set1_pd(-0.0);
            int const half_n = N >> 1;
            int k = 1;
            for (; k + 3 < half_n; k += 4) {
                int const nk_lo = N - k - 3;
                __m256d const ar = _mm256_loadu_pd(re + k);
                __m256d const ai = _mm256_loadu_pd(im + k);
                __m256d const br = _mm256_permute4x64_pd(_mm256_loadu_pd(re + nk_lo), 0x1B);
                __m256d const bi = _mm256_permute4x64_pd(_mm256_loadu_pd(im + nk_lo), 0x1B);
                __m256d const fer = _mm256_mul_pd(vhalf, _mm256_add_pd(ar, br));
                __m256d const fei = _mm256_mul_pd(vhalf, _mm256_sub_pd(ai, bi));
                __m256d const for_ = _mm256_mul_pd(vhalf, _mm256_add_pd(ai, bi));
                __m256d const foi = _mm256_mul_pd(vhalf, _mm256_sub_pd(br, ar));
                __m256d const wr = _mm256_loadu_pd(cos_m + k);
                __m256d const wi = _mm256_xor_pd(_mm256_loadu_pd(sin_m + k), vneg);
                __m256d const tr = _mm256_sub_pd(_mm256_mul_pd(wr, for_), _mm256_mul_pd(wi, foi));
                __m256d const ti = _mm256_add_pd(_mm256_mul_pd(wr, foi), _mm256_mul_pd(wi, for_));
                __m256d const xkr = _mm256_add_pd(fer, tr);
                __m256d const xki = _mm256_add_pd(fei, ti);
                __m256d const xnkr = _mm256_sub_pd(fer, tr);
                __m256d const xnki = _mm256_sub_pd(fei, ti);
                __m256d const pk = _mm256_add_pd(_mm256_mul_pd(xkr, xkr), _mm256_mul_pd(xki, xki));
                __m256d const pnk = _mm256_add_pd(_mm256_mul_pd(xnkr, xnkr), _mm256_mul_pd(xnki, xnki));
                _mm256_storeu_pd(P + k, pk);
                _mm256_storeu_pd(P + nk_lo, _mm256_permute4x64_pd(pnk, 0x1B));
            }
            for (; k <= half_n; ++k) {
                int const nk = N - k;
                double const ar = re[k], ai = im[k];
                double const br = re[nk], bi = im[nk];
                double const fer = 0.5 * (ar + br);
                double const fei = 0.5 * (ai - bi);
                double const for_ = 0.5 * (ai + bi);
                double const foi = 0.5 * (br - ar);
                double const wr = cos_m[k];
                double const wi = -sin_m[k];
                double const tr = wr * for_ - wi * foi;
                double const ti = wr * foi + wi * for_;
                double const xkr = fer + tr, xki = fei + ti;
                double const xnkr = fer - tr, xnki = fei - ti;
                P[k] = xkr * xkr + xki * xki;
                P[nk] = xnkr * xnkr + xnki * xnki;
            }
        }

#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void fft_real_ifft_pack_avx2(const double *__restrict P, int N, const double *__restrict cos_m,
                                     const double *__restrict sin_m, double *__restrict re,
                                     double *__restrict im) noexcept {
            __m256d const vhalf = _mm256_set1_pd(0.5);
            int k = 1;
            for (; k + 3 < N; k += 4) {
                int const nk_lo = N - k - 3;
                __m256d const pk = _mm256_loadu_pd(P + k);
                __m256d const pnk = _mm256_permute4x64_pd(_mm256_loadu_pd(P + nk_lo), 0x1B);
                __m256d const ak = _mm256_mul_pd(vhalf, _mm256_add_pd(pk, pnk));
                __m256d const dk = _mm256_mul_pd(vhalf, _mm256_sub_pd(pk, pnk));
                __m256d const c = _mm256_loadu_pd(cos_m + k);
                __m256d const s = _mm256_loadu_pd(sin_m + k);
                _mm256_storeu_pd(re + k, _mm256_sub_pd(ak, _mm256_mul_pd(dk, s)));
                _mm256_storeu_pd(im + k, _mm256_mul_pd(dk, c));
            }
            for (; k < N; ++k) {
                size_t const ku = static_cast<size_t>(k);
                size_t const nku = static_cast<size_t>(N) - ku;
                double const ak = 0.5 * (P[ku] + P[nku]);
                double const dk = 0.5 * (P[ku] - P[nku]);
                double const c = cos_m[ku];
                double const s = sin_m[ku];
                re[ku] = ak - dk * s;
                im[ku] = dk * c;
            }
        }
#elif TAK_ARM_NEON
        void fft_deinterleave_scale_neon(const double *__restrict x, int pairs, double inv_scale, double *__restrict re,
                                         double *__restrict im) noexcept {
            float64x2_t const vinv = vdupq_n_f64(inv_scale);
            int k = 0;
            for (; k + 1 < pairs; k += 2) {
                std::ptrdiff_t const k2 = static_cast<std::ptrdiff_t>(k) * 2;
                float64x2x2_t const d = vld2q_f64(x + k2);
                vst1q_f64(re + k, vmulq_f64(d.val[0], vinv));
                vst1q_f64(im + k, vmulq_f64(d.val[1], vinv));
            }
            for (; k < pairs; ++k) {
                std::ptrdiff_t const k2 = static_cast<std::ptrdiff_t>(k) * 2;
                re[k] = x[k2] * inv_scale;
                im[k] = x[k2 + 1] * inv_scale;
            }
        }
#endif

        void radix2_complex_fft_inplace(double *re, double *im, int N, bool inverse, const FftTwiddleTable &tw) {
            for (const auto &p : tw.bitrev_pairs) {
                std::swap(re[p.first], re[p.second]);
                std::swap(im[p.first], im[p.second]);
            }
#if TAK_X86_SIMD
            bool const use_avx2 = takx::simd::cpu_supports_avx2();
#elif TAK_ARM_NEON
            bool const use_neon = !takx::simd::simd_disabled();
#endif
            auto run_stage = [&](double *r_p, double *i_p, int sub_n, int len) {
                int const half = len >> 1;
                const double *sc = tw.stage_cos.data() + (half - 1);
                const double *ss = tw.stage_sin.data() + (half - 1);
#if TAK_X86_SIMD
                if (use_avx2 && sub_n >= 8) {
                    if (half == 1) {
                        if (inverse)
                            radix2_fft_stage_len2_avx2<true>(r_p, i_p, sub_n, sc[0], ss[0]);
                        else
                            radix2_fft_stage_len2_avx2<false>(r_p, i_p, sub_n, sc[0], ss[0]);
                        return;
                    }
                    if (half == 2) {
                        if (inverse)
                            radix2_fft_stage_len4_avx2<true>(r_p, i_p, sub_n, sc, ss);
                        else
                            radix2_fft_stage_len4_avx2<false>(r_p, i_p, sub_n, sc, ss);
                        return;
                    }
                    if (half >= 4) {
                        if (inverse)
                            radix2_fft_stage_avx2<true>(r_p, i_p, sub_n, len, sc, ss);
                        else
                            radix2_fft_stage_avx2<false>(r_p, i_p, sub_n, len, sc, ss);
                        return;
                    }
                }
#elif TAK_ARM_NEON
                if (use_neon && half >= 2) {
                    if (inverse)
                        radix2_fft_stage_neon<true>(r_p, i_p, sub_n, len, sc, ss);
                    else
                        radix2_fft_stage_neon<false>(r_p, i_p, sub_n, len, sc, ss);
                    return;
                }
#endif
                for (int i = 0; i < sub_n; i += len) {
                    for (int k = 0; k < half; ++k) {
                        double const wr = sc[k];
                        double const wi = inverse ? ss[k] : -ss[k];
                        int const idx1 = i + k;
                        int const idx2 = idx1 + half;
                        double const ur = r_p[idx1];
                        double const ui = i_p[idx1];
                        double const vr = r_p[idx2] * wr - i_p[idx2] * wi;
                        double const vi = r_p[idx2] * wi + i_p[idx2] * wr;
                        r_p[idx1] = ur + vr;
                        i_p[idx1] = ui + vi;
                        r_p[idx2] = ur - vr;
                        i_p[idx2] = ui - vi;
                    }
                }
            };

            constexpr int kSubBlock = 1024;
#if TAK_X86_SIMD
            if (use_avx2 && N >= 8) {
                auto run_sub_avx2 = [&](double *r_p, double *i_p, int sub_n, int len_start, int len_end) {
                    int len = len_start;
                    if (len == 2 && len_end >= 4) {
                        const double *sc2 = tw.stage_cos.data();
                        const double *ss2 = tw.stage_sin.data();
                        const double *sc4 = tw.stage_cos.data() + 1;
                        const double *ss4 = tw.stage_sin.data() + 1;
                        if (inverse)
                            radix2_fft_stage_len2_4_avx2<true>(r_p, i_p, sub_n, sc2[0], ss2[0], sc4, ss4);
                        else
                            radix2_fft_stage_len2_4_avx2<false>(r_p, i_p, sub_n, sc2[0], ss2[0], sc4, ss4);
                        len = 8;
                    }
                    for (; (len << 1) <= len_end; len <<= 2) {
                        int const h1 = len >> 1;
                        int const h2 = len;
                        const double *sc1 = tw.stage_cos.data() + (h1 - 1);
                        const double *ss1 = tw.stage_sin.data() + (h1 - 1);
                        const double *sc2 = tw.stage_cos.data() + (h2 - 1);
                        const double *ss2 = tw.stage_sin.data() + (h2 - 1);
                        if (inverse)
                            radix2_fft_stage_pair_avx2<true>(r_p, i_p, sub_n, len, sc1, ss1, sc2, ss2);
                        else
                            radix2_fft_stage_pair_avx2<false>(r_p, i_p, sub_n, len, sc1, ss1, sc2, ss2);
                    }
                    if (len <= len_end) {
                        run_stage(r_p, i_p, sub_n, len);
                    }
                };
                if (N > kSubBlock) {
                    for (int blk = 0; blk < N; blk += kSubBlock) {
                        run_sub_avx2(re + blk, im + blk, kSubBlock, 2, kSubBlock);
                    }
                    run_sub_avx2(re, im, N, kSubBlock << 1, N);
                } else {
                    run_sub_avx2(re, im, N, 2, N);
                }
                return;
            }
#endif
            if (N > kSubBlock) {
                for (int blk = 0; blk < N; blk += kSubBlock) {
                    for (int len = 2; len <= kSubBlock; len <<= 1) {
                        run_stage(re + blk, im + blk, kSubBlock, len);
                    }
                }
                for (int len = kSubBlock << 1; len <= N; len <<= 1) {
                    run_stage(re, im, N, len);
                }
            } else {
                for (int len = 2; len <= N; len <<= 1) {
                    run_stage(re, im, N, len);
                }
            }
        }
    } // namespace

    void compute_autocorr_fft(const double *x, int len, int max_lag, double *r_out) {
        if (max_lag < 0) return;
        std::fill_n(r_out, static_cast<size_t>(max_lag) + size_t{1}, 0.0);
        if (x == nullptr || len <= 0) return;

        int const eff_lag = std::min(max_lag, len - 1);
        double max_abs = 0.0;
#if TAK_X86_SIMD
        if (takx::simd::cpu_supports_avx2() && len >= 16) {
            max_abs = fft_max_abs_d_avx2(x, len);
        } else
#endif
        {
            for (int i = 0; i < len; ++i) {
                double const ax = std::abs(x[i]);
                if (ax > max_abs) max_abs = ax;
            }
        }
        if (max_abs <= 1e-18 || !std::isfinite(max_abs)) return;

        int M = 16;
        int log2_m = 4;
        while (M < len + eff_lag) {
            M <<= 1;
            ++log2_m;
        }
        uint64_t const eff_u = static_cast<uint64_t>(eff_lag);
        uint64_t const direct_macs = (eff_u + 1ULL) * static_cast<uint64_t>(len) - eff_u * (eff_u + 1ULL) / 2ULL;
        uint64_t const fft_macs = 2ULL * static_cast<uint64_t>(M) * static_cast<uint64_t>(log2_m);

        if (direct_macs <= fft_macs || log2_m > 18) {
            takx::simd::autocorr_range_d_simd(x, len, r_out, 0, eff_lag);
            count_lpc_search_macs(direct_macs);
            return;
        }

        int const N = M >> 1;
        const FftTwiddleTable &tw = get_fft_twiddles(log2_m);
        double const inv_scale = 1.0 / max_abs;

        thread_local std::vector<double> tl_fft_buf;
        size_t const nu = static_cast<size_t>(N);
        size_t stride = nu + 16u;
        if ((stride & 511u) == 0u) stride += 16u;
        size_t const need = stride * 2u + nu + size_t{1};
        if (tl_fft_buf.size() < need) tl_fft_buf.resize(need);
        double *re = tl_fft_buf.data();
        double *im = tl_fft_buf.data() + stride;
        double *P = tl_fft_buf.data() + stride * 2u;
        int const pairs = len >> 1;
#if TAK_X86_SIMD
        bool const fft_avx2 = takx::simd::cpu_supports_avx2();
        if (fft_avx2) {
            fft_deinterleave_scale_avx2(x, pairs, inv_scale, re, im);
        } else
#elif TAK_ARM_NEON
        if (!takx::simd::simd_disabled()) {
            fft_deinterleave_scale_neon(x, pairs, inv_scale, re, im);
        } else
#endif
        {
            for (int k = 0; k < pairs; ++k) {
                std::ptrdiff_t const k2 = static_cast<std::ptrdiff_t>(k) * 2;
                re[k] = x[k2] * inv_scale;
                im[k] = x[k2 + 1] * inv_scale;
            }
        }
        int re_zero = pairs;
        if ((len & 1) != 0) {
            re[pairs] = x[len - 1] * inv_scale;
            re_zero = pairs + 1;
        }
        std::fill_n(re + re_zero, nu - static_cast<size_t>(re_zero), 0.0);
        std::fill_n(im + pairs, nu - static_cast<size_t>(pairs), 0.0);

        radix2_complex_fft_inplace(re, im, N, false, tw);

        double const x0 = re[0] + im[0];
        double const xn = re[0] - im[0];
        P[0] = x0 * x0;
        P[nu] = xn * xn;
#if TAK_X86_SIMD
        if (fft_avx2 && N >= 16) {
            fft_real_power_unpack_avx2(re, im, N, tw.cos_m.data(), tw.sin_m.data(), P);
        } else
#endif
        {
            for (int k = 1; k <= (N >> 1); ++k) {
                int const nk = N - k;
                double const ar = re[static_cast<size_t>(k)];
                double const ai = im[static_cast<size_t>(k)];
                double const br = re[static_cast<size_t>(nk)];
                double const bi = im[static_cast<size_t>(nk)];
                double const fer = 0.5 * (ar + br);
                double const fei = 0.5 * (ai - bi);
                double const for_ = 0.5 * (ai + bi);
                double const foi = 0.5 * (br - ar);
                double const wr = tw.cos_m[static_cast<size_t>(k)];
                double const wi = -tw.sin_m[static_cast<size_t>(k)];
                double const tr = wr * for_ - wi * foi;
                double const ti = wr * foi + wi * for_;
                double const xkr = fer + tr;
                double const xki = fei + ti;
                double const xnkr = fer - tr;
                double const xnki = fei - ti;
                P[static_cast<size_t>(k)] = xkr * xkr + xki * xki;
                P[static_cast<size_t>(nk)] = xnkr * xnkr + xnki * xnki;
            }
        }

        re[0] = 0.5 * (P[0] + P[static_cast<size_t>(N)]);
        im[0] = 0.5 * (P[0] - P[static_cast<size_t>(N)]);
#if TAK_X86_SIMD
        if (fft_avx2 && N >= 8) {
            fft_real_ifft_pack_avx2(P, N, tw.cos_m.data(), tw.sin_m.data(), re, im);
        } else
#endif
        {
            for (int k = 1; k < N; ++k) {
                size_t const ku = static_cast<size_t>(k);
                size_t const nku = static_cast<size_t>(N) - ku;
                double const ak = 0.5 * (P[ku] + P[nku]);
                double const dk = 0.5 * (P[ku] - P[nku]);
                double const c = tw.cos_m[ku];
                double const s = tw.sin_m[ku];
                re[ku] = ak - dk * s;
                im[ku] = dk * c;
            }
        }

        radix2_complex_fft_inplace(re, im, N, true, tw);

        double const out_scale = (max_abs * max_abs) / static_cast<double>(N);
        for (int lag = 0; lag <= eff_lag; ++lag) {
            double const v = ((lag & 1) == 0) ? re[static_cast<size_t>(lag >> 1)] : im[static_cast<size_t>(lag >> 1)];
            r_out[lag] = v * out_scale;
        }
        r_out[0] = std::max(0.0, r_out[0]);
        count_lpc_search_macs(fft_macs);
    }

    // Autocorrelation + Levinson-Durbin producing PARCOR reflection coefficients.
    // win_mode: 0 = Unwindowed Yule-Walker, 1 = Tukey(0.2), 2 = Hann.
    void compute_windowed_parcor_multi(const int64_t *x, int len, int max_order, int win_mode,
                                       std::span<const uint8_t> grids, std::vector<std::vector<int32_t>> &qs_out,
                                       std::vector<double> *E_by_order_out) {
        qs_out.assign(grids.size(), std::vector<int32_t>(static_cast<size_t>(std::max(0, max_order)), 0));
        if (E_by_order_out != nullptr) {
            E_by_order_out->assign(static_cast<size_t>(std::max(0, max_order)) + size_t{1}, 1e30);
        }
        if (grids.empty() || len < 8 || max_order <= 0) return;

        thread_local std::vector<double> tl_win_x;
        size_t const len_u = static_cast<size_t>(len);
        if (tl_win_x.size() < len_u) tl_win_x.resize(len_u);
        double *w = tl_win_x.data();
        if (win_mode == 0) {
            for (int i = 0; i < len; ++i) w[i] = static_cast<double>(x[i]);
        } else {
            struct WinCacheSlot {
                int len = 0;
                int win_mode = -1;
                uint64_t stamp = 0;
                std::vector<double> coeff;
            };
            thread_local WinCacheSlot tl_win_cache[32]{};
            thread_local uint64_t tl_win_stamp = 0;
            uint64_t const cur_stamp = ++tl_win_stamp;
            WinCacheSlot *slot = nullptr;
            int evict = 0;
            uint64_t oldest = tl_win_cache[0].stamp;
            for (int s = 0; s < 32; ++s) {
                if (tl_win_cache[s].len == len && tl_win_cache[s].win_mode == win_mode) {
                    slot = &tl_win_cache[s];
                    break;
                }
                if (tl_win_cache[s].stamp < oldest) {
                    oldest = tl_win_cache[s].stamp;
                    evict = s;
                }
            }
            if (slot == nullptr) {
                slot = &tl_win_cache[evict];
                slot->len = len;
                slot->win_mode = win_mode;
                slot->coeff.resize(len_u);
                constexpr double kPi = takx::det::kPi;
                if (win_mode == 2) {
                    double const inv_n = 2.0 * kPi / static_cast<double>(len - 1);
                    for (int i = 0; i < len; ++i) {
                        slot->coeff[static_cast<size_t>(i)] =
                            0.5 - 0.5 * takx::det::det_cos(inv_n * static_cast<double>(i));
                    }
                } else {
                    int const edge = std::max(2, len / (win_mode == 1 ? 10 : win_mode == 3 ? 4 : win_mode == 4 ? 20 : 2));
                    double const inv_e = kPi / static_cast<double>(edge);
                    for (int i = 0; i < len; ++i) {
                        double tap = 1.0;
                        if (i < edge)
                            tap = 0.5 * (1.0 - takx::det::det_cos(inv_e * static_cast<double>(i)));
                        else if (i >= len - edge)
                            tap = 0.5 * (1.0 - takx::det::det_cos(inv_e * static_cast<double>(len - 1 - i)));
                        slot->coeff[static_cast<size_t>(i)] = tap;
                    }
                }
            }
            slot->stamp = cur_stamp;
            const double *wc = slot->coeff.data();
            for (int i = 0; i < len; ++i) w[i] = static_cast<double>(x[i]) * wc[i];
        }

        thread_local std::vector<double> tl_r;
        size_t const r_need = static_cast<size_t>(max_order) + size_t{1};
        if (tl_r.size() < r_need) tl_r.resize(r_need);
        double *r = tl_r.data();
        std::fill_n(r, r_need, 0.0);
        compute_autocorr_fft(w, len, std::min(max_order, len - 1), r);
        if (r[0] <= 1e-12) return;
        if (E_by_order_out != nullptr) {
            (*E_by_order_out)[0] = r[0] / static_cast<double>(len);
        }
        {
            int const wnc = RX(WNC, 6);
            if (wnc == 6) r[0] *= 1.000001;
            else if (wnc == 7) r[0] *= 1.0000001;
            else if (wnc == 8) r[0] *= 1.00000001;
            else if (wnc == 9) r[0] *= 1.000000001;
            else if (wnc == 12) r[0] *= 1.000000000001;
        }
        if (RX(SCHUR, 0) != 0) {
            // Closed loop: each reflection coefficient is optimal for the quantised ones before it.
            for (size_t gi = 0; gi < grids.size(); ++gi) {
                std::vector<double> p(static_cast<size_t>(max_order) + 1, 0.0), pn(p);
                p[0] = 1.0;
                double err = r[0];
                for (int m = 1; m <= max_order; ++m) {
                    double c = 0.0;
                    for (int i = 0; i < m; ++i) {
                        double s = 0.0;
                        for (int j = 0; j < m; ++j) s += p[static_cast<size_t>(j)] * r[std::abs(m - i - j)];
                        c += p[static_cast<size_t>(i)] * s;
                    }
                    if (err <= 1e-18) break;
                    double const k = std::clamp(-c / err, -0.99985, 0.99985);
                    if (!std::isfinite(k)) break;
                    int32_t const qc = quant_parcor_code(m - 1, k, grids[gi]);
                    qs_out[gi][static_cast<size_t>(m - 1)] = qc;
                    double const kq = static_cast<double>(dequant_parcor_q15(m - 1, qc, grids[gi])) / 32768.0;
                    pn = p;
                    for (int j = 1; j <= m; ++j) pn[static_cast<size_t>(j)] = p[static_cast<size_t>(j)] + kq * p[static_cast<size_t>(m - j)];
                    p = pn;
                    err = err * (1.0 + kq * kq) + 2.0 * kq * c;
                    if (E_by_order_out != nullptr && gi == 0) (*E_by_order_out)[static_cast<size_t>(m)] = std::max(1e-12, err / static_cast<double>(len));
                }
            }
            return;
        }

        thread_local std::vector<double> tl_a;
        thread_local std::vector<double> tl_a_prev;
        if (tl_a.size() < r_need) tl_a.resize(r_need);
        if (tl_a_prev.size() < r_need) tl_a_prev.resize(r_need);
        double *a = tl_a.data();
        double *a_prev = tl_a_prev.data();
        std::fill_n(a, r_need, 0.0);
        std::fill_n(a_prev, r_need, 0.0);
        double E = r[0];
        for (int m = 1; m <= max_order; ++m) {
            double acc = r[m];
            for (int j = 1; j < m; ++j) acc += a_prev[j] * r[m - j];
            if (E <= 1e-18) break;
            double const k = -acc / E;
            if (!std::isfinite(k) || std::abs(k) >= 0.99985) break;
            for (size_t gi = 0; gi < grids.size(); ++gi) {
                qs_out[gi][static_cast<size_t>(m - 1)] = quant_parcor_code(m - 1, k, grids[gi]);
            }
            a[m] = k;
            for (int j = 1; j < m; ++j) {
                a[j] = a_prev[j] + k * a_prev[m - j];
            }
            std::copy_n(a, static_cast<size_t>(m) + size_t{1}, a_prev);
            E *= (1.0 - k * k);
            if (E_by_order_out != nullptr) {
                (*E_by_order_out)[static_cast<size_t>(m)] = std::max(1e-12, E / static_cast<double>(len));
            }
            if (E <= 1e-12) break;
        }
    }

    void compute_windowed_parcor(const int64_t *x, int len, int max_order, int win_mode, uint8_t grid_mode,
                                 std::vector<int32_t> &q_out) {
        std::vector<std::vector<int32_t>> qs;
        std::array<uint8_t, 1> const g{grid_mode};
        compute_windowed_parcor_multi(x, len, max_order, win_mode, g, qs);
        q_out = std::move(qs[0]);
    }

    // Small dense symmetric linear solver.
    bool solve_linear_system(std::vector<double> A, std::vector<double> b, int n, std::vector<double> &x) {
        x.assign(static_cast<size_t>(n), 0.0);
        if (n <= 0) return true;
        for (int col = 0; col < n; ++col) {
            int piv = col;
            double max_v = std::abs(A[static_cast<size_t>(col) * static_cast<size_t>(n) + static_cast<size_t>(col)]);
            for (int r = col + 1; r < n; ++r) {
                double const v =
                    std::abs(A[static_cast<size_t>(r) * static_cast<size_t>(n) + static_cast<size_t>(col)]);
                if (v > max_v) {
                    max_v = v;
                    piv = r;
                }
            }
            if (!std::isfinite(max_v) || max_v < 1e-12) return false;
            if (piv != col) {
                for (int j = col; j < n; ++j) {
                    std::swap(A[static_cast<size_t>(col) * static_cast<size_t>(n) + static_cast<size_t>(j)],
                              A[static_cast<size_t>(piv) * static_cast<size_t>(n) + static_cast<size_t>(j)]);
                }
                std::swap(b[static_cast<size_t>(col)], b[static_cast<size_t>(piv)]);
            }
            double const inv_d = 1.0 / A[static_cast<size_t>(col) * static_cast<size_t>(n) + static_cast<size_t>(col)];
            for (int r = col + 1; r < n; ++r) {
                double const f = A[static_cast<size_t>(r) * static_cast<size_t>(n) + static_cast<size_t>(col)] * inv_d;
                if (f == 0.0) continue;
                for (int j = col + 1; j < n; ++j) {
                    A[static_cast<size_t>(r) * static_cast<size_t>(n) + static_cast<size_t>(j)] -=
                        f * A[static_cast<size_t>(col) * static_cast<size_t>(n) + static_cast<size_t>(j)];
                }
                b[static_cast<size_t>(r)] -= f * b[static_cast<size_t>(col)];
            }
        }
        for (int r = n - 1; r >= 0; --r) {
            double s = b[static_cast<size_t>(r)];
            for (int j = r + 1; j < n; ++j) {
                s -= A[static_cast<size_t>(r) * static_cast<size_t>(n) + static_cast<size_t>(j)] *
                     x[static_cast<size_t>(j)];
            }
            double const d = A[static_cast<size_t>(r) * static_cast<size_t>(n) + static_cast<size_t>(r)];
            if (!std::isfinite(d) || std::abs(d) < 1e-12) return false;
            double const val = s / d;
            if (!std::isfinite(val)) return false;
            x[static_cast<size_t>(r)] = val;
        }
        return true;
    }

    // Fast symmetric positive-definite Cholesky L L^T solver (2x faster & more stable than GE).
    bool cholesky_solve_spd(const std::vector<double> &A, const std::vector<double> &b, int n, std::vector<double> &x) {
        x.assign(static_cast<size_t>(n), 0.0);
        if (n <= 0) return true;
        std::vector<double> L(static_cast<size_t>(n * n), 0.0);
        for (int i = 0; i < n; ++i) {
            double *Li = L.data() + static_cast<size_t>(i * n);
            for (int j = 0; j <= i; ++j) {
                const double *Lj = L.data() + static_cast<size_t>(j * n);
                double s = A[static_cast<size_t>(i) * static_cast<size_t>(n) + static_cast<size_t>(j)];
                for (int k = 0; k < j; ++k) s -= Li[k] * Lj[k];
                if (i == j) {
                    if (!std::isfinite(s) || s <= 1e-18) return false;
                    Li[j] = std::sqrt(s);
                } else {
                    Li[j] = s / Lj[j];
                }
            }
        }
        std::vector<double> y(static_cast<size_t>(n), 0.0);
        for (int i = 0; i < n; ++i) {
            const double *Li = L.data() + static_cast<size_t>(i * n);
            double s = b[static_cast<size_t>(i)];
            for (int k = 0; k < i; ++k) s -= Li[k] * y[static_cast<size_t>(k)];
            y[static_cast<size_t>(i)] = s / Li[i];
        }
        for (int i = n - 1; i >= 0; --i) {
            double s = y[static_cast<size_t>(i)];
            for (int k = i + 1; k < n; ++k)
                s -= L[static_cast<size_t>(k) * static_cast<size_t>(n) + static_cast<size_t>(i)] *
                     x[static_cast<size_t>(k)];
            double const val = s / L[static_cast<size_t>(i) * static_cast<size_t>(n) + static_cast<size_t>(i)];
            if (!std::isfinite(val)) return false;
            x[static_cast<size_t>(i)] = val;
        }
        return true;
    }

    // Levinson step-down: converts direct lag-order predictor taps c_lag[0..P-1] -> reflection coeffs k[0..P-1].
    // Returns false if polynomial has a pole on/outside unit circle (|k_m| >= 0.99985).
    bool direct_to_parcor(const std::vector<double> &c_lag, std::vector<double> &k_out) {
        int const P = static_cast<int>(c_lag.size());
        k_out.assign(static_cast<size_t>(P), 0.0);
        if (P == 0) return true;
        std::vector<double> a(static_cast<size_t>(P));
        for (int j = 0; j < P; ++j) a[static_cast<size_t>(j)] = -c_lag[static_cast<size_t>(j)];
        std::vector<double> a_prev(static_cast<size_t>(P));
        for (int m = P - 1; m >= 0; --m) {
            double const km = a[static_cast<size_t>(m)];
            if (!std::isfinite(km) || std::abs(km) >= 0.99985) return false;
            k_out[static_cast<size_t>(m)] = km;
            if (m == 0) break;
            double const inv_d = 1.0 / (1.0 - km * km);
            for (int j = 0; j < m; ++j) {
                a_prev[static_cast<size_t>(j)] =
                    (a[static_cast<size_t>(j)] - km * a[static_cast<size_t>(m - 1 - j)]) * inv_d;
            }
            a.swap(a_prev);
        }
        return true;
    }

    // Exact Covariance Cholesky + IRLS-L1 LPC Estimator (returns lag-order float taps c_lag[0..P-1]).
    // Unweighted stage uses exact O(N*P + P^2) shift-invariance; IRLS stage uses contiguous AVX2-friendly loops.
    double irls_eval_err_f64(const double *x_base, const double *y_base, double y_scale, int n_rows, int step, int P,
                             const double *a_rev, double *err_out, int &cnt_out) noexcept {
#if TAK_X86_SIMD
        if (takx::simd::cpu_supports_avx2() && P >= 4 && n_rows >= step * 4) {
            return irls_eval_err_avx2(x_base, y_base, y_scale, n_rows, step, P, a_rev, err_out, cnt_out);
        }
#elif TAK_ARM_NEON
        if (!takx::simd::simd_disabled() && P >= 2 && n_rows >= step * 2) {
            return irls_eval_err_neon(x_base, y_base, y_scale, n_rows, step, P, a_rev, err_out, cnt_out);
        }
#endif
        double sum_abs = 0.0;
        int cnt = 0;
        for (int t = 0; t < n_rows; t += step) {
            const double *xv = x_base + t;
            double pred = 0.0;
            for (int u = 0; u < P; ++u) pred += a_rev[u] * xv[u];
            double const ae = std::abs(y_scale * y_base[t] - pred);
            err_out[t] = ae;
            sum_abs += ae;
            ++cnt;
        }
        cnt_out = cnt;
        return sum_abs;
    }

    void irls_accum_gram_f64(const double *x_base, const double *y_base, double y_scale, const double *err, int n_rows,
                             int step, int P, double eps, double *Gw, double *rw) noexcept {
#if TAK_X86_SIMD
        if (takx::simd::cpu_supports_avx2() && P >= 4) {
            irls_accum_gram_avx2(x_base, y_base, y_scale, err, n_rows, step, P, eps, Gw, rw);
            return;
        }
#elif TAK_ARM_NEON
        if (!takx::simd::simd_disabled() && P >= 2) {
            irls_accum_gram_neon(x_base, y_base, y_scale, err, n_rows, step, P, eps, Gw, rw);
            return;
        }
#endif
        for (int t = 0; t < n_rows; t += step) {
            double const wi = 1.0 / (eps + err[t]);
            double const wy = (wi * y_scale) * y_base[t];
            const double *xv = x_base + t;
            for (int r = 0; r < P; ++r) {
                double const wvr = wi * xv[r];
                rw[r] += wy * xv[r];
                double *Gr = Gw + static_cast<size_t>(r) * static_cast<size_t>(P);
                for (int c = r; c < P; ++c) Gr[c] += wvr * xv[c];
            }
        }
    }

    namespace {
#if TAK_X86_SIMD
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void cov_stage1_avx2(const double *__restrict xf, int P, int n_rows, double *__restrict R,
                             double *__restrict rhs) noexcept {
            const double *__restrict p_cur = xf + P;
            const double *__restrict p_m1 = xf + (P - 1);
            size_t const P_u = static_cast<size_t>(P);
            int c = 0;
            for (; c + 3 < P; c += 4) {
                __m256d sr0 = _mm256_setzero_pd();
                __m256d sb = _mm256_setzero_pd();
                const double *__restrict pm = xf + (P - 4 - c);
                for (int t = 0; t < n_rows; ++t) {
                    __m256d const xmc = _mm256_permute4x64_pd(_mm256_loadu_pd(pm + t), 0x1B);
                    sr0 = _mm256_add_pd(sr0, _mm256_mul_pd(_mm256_set1_pd(p_m1[t]), xmc));
                    sb = _mm256_add_pd(sb, _mm256_mul_pd(_mm256_set1_pd(p_cur[t]), xmc));
                }
                alignas(32) double r0_arr[4];
                _mm256_store_pd(r0_arr, sr0);
                _mm256_storeu_pd(R + c, sr0);
                _mm256_storeu_pd(rhs + c, sb);
                for (int k = 0; k < 4; ++k) {
                    R[(static_cast<size_t>(c) + static_cast<size_t>(k)) * P_u] = r0_arr[k];
                }
            }
            for (; c < P; ++c) {
                double s_r0 = 0.0, s_b = 0.0;
                const double *__restrict p_mc = xf + (P - 1 - c);
                for (int t = 0; t < n_rows; ++t) {
                    s_r0 += p_m1[t] * p_mc[t];
                    s_b += p_cur[t] * p_mc[t];
                }
                size_t const cu = static_cast<size_t>(c);
                R[cu] = s_r0;
                R[cu * P_u] = s_r0;
                rhs[cu] = s_b;
            }
        }
#elif TAK_ARM_NEON
        void cov_stage1_neon(const double *__restrict xf, int P, int n_rows, double *__restrict R,
                             double *__restrict rhs) noexcept {
            const double *__restrict p_cur = xf + P;
            const double *__restrict p_m1 = xf + (P - 1);
            size_t const P_u = static_cast<size_t>(P);
            int c = 0;
            for (; c + 1 < P; c += 2) {
                float64x2_t sr0 = vdupq_n_f64(0.0);
                float64x2_t sb = vdupq_n_f64(0.0);
                const double *__restrict pm = xf + (P - 2 - c);
                for (int t = 0; t < n_rows; ++t) {
                    float64x2_t const raw = vld1q_f64(pm + t);
                    float64x2_t const xmc = vextq_f64(raw, raw, 1);
                    sr0 = vaddq_f64(sr0, vmulq_f64(vdupq_n_f64(p_m1[t]), xmc));
                    sb = vaddq_f64(sb, vmulq_f64(vdupq_n_f64(p_cur[t]), xmc));
                }
                alignas(16) double r0_arr[2];
                vst1q_f64(r0_arr, sr0);
                vst1q_f64(R + c, sr0);
                vst1q_f64(rhs + c, sb);
                R[static_cast<size_t>(c) * P_u] = r0_arr[0];
                R[(static_cast<size_t>(c) + size_t{1}) * P_u] = r0_arr[1];
            }
            for (; c < P; ++c) {
                double s_r0 = 0.0, s_b = 0.0;
                const double *__restrict p_mc = xf + (P - 1 - c);
                for (int t = 0; t < n_rows; ++t) {
                    s_r0 += p_m1[t] * p_mc[t];
                    s_b += p_cur[t] * p_mc[t];
                }
                size_t const cu = static_cast<size_t>(c);
                R[cu] = s_r0;
                R[cu * P_u] = s_r0;
                rhs[cu] = s_b;
            }
        }
#endif
    } // namespace

    bool compute_cov_irls_lpc(const int64_t *x, int len, int P, int irls_iters, std::vector<double> &c_lag_out,
                              std::vector<double> *c_lag_pass1_out) {
        c_lag_out.clear();
        if (c_lag_pass1_out != nullptr) c_lag_pass1_out->clear();
        if (P <= 0 || len <= P + 16) return false;
        thread_local std::vector<double> tl_xf;
        thread_local std::vector<double> tl_R;
        thread_local std::vector<double> tl_rhs;
        tl_xf.resize(static_cast<size_t>(len));
        double *xf = tl_xf.data();
        for (int i = 0; i < len; ++i) xf[i] = static_cast<double>(x[i]);

        // Stage 1: Exact unweighted covariance matrix R(r, c) = sum_{i=P}^{len-1} x[i-1-r] x[i-1-c] in O(N*P + P^2).
        size_t const P_u = static_cast<size_t>(P);
        tl_R.assign(P_u * P_u, 0.0);
        tl_rhs.assign(P_u, 0.0);
        double *R_ptr = tl_R.data();
        double *rhs_ptr = tl_rhs.data();
        int const n_rows = len - P;
#if TAK_X86_SIMD
        if (takx::simd::cpu_supports_avx2() && P >= 4) {
            cov_stage1_avx2(xf, P, n_rows, R_ptr, rhs_ptr);
        } else
#elif TAK_ARM_NEON
        if (!takx::simd::simd_disabled() && P >= 2) {
            cov_stage1_neon(xf, P, n_rows, R_ptr, rhs_ptr);
        } else
#endif
        {
            for (int c = 0; c < P; ++c) {
                double s_r0 = 0.0;
                double s_b = 0.0;
                const double *p_cur = xf + P;
                const double *p_m1 = xf + (P - 1);
                const double *p_mc = xf + (P - 1 - c);
                for (int t = 0; t < n_rows; ++t) {
                    s_r0 += p_m1[t] * p_mc[t];
                    s_b += p_cur[t] * p_mc[t];
                }
                size_t const cu = static_cast<size_t>(c);
                R_ptr[cu] = s_r0;
                R_ptr[cu * P_u] = s_r0;
                rhs_ptr[cu] = s_b;
            }
        }
        for (int r = 0; r + 1 < P; ++r) {
            for (int c = r; c + 1 < P; ++c) {
                double const val = R_ptr[static_cast<size_t>(r) * P_u + static_cast<size_t>(c)] +
                                   xf[P - 2 - r] * xf[P - 2 - c] - xf[len - 2 - r] * xf[len - 2 - c];
                R_ptr[(static_cast<size_t>(r) + size_t{1}) * P_u + (static_cast<size_t>(c) + size_t{1})] = val;
                R_ptr[(static_cast<size_t>(c) + size_t{1}) * P_u + (static_cast<size_t>(r) + size_t{1})] = val;
            }
        }
        count_lpc_search_macs(2ULL * static_cast<uint64_t>(P) * static_cast<uint64_t>(n_rows));
        double trace = 0.0;
        for (int r = 0; r < P; ++r) trace += R_ptr[static_cast<size_t>(r) * P_u + static_cast<size_t>(r)];
        if (trace <= 1e-12) return false;
        double const ridge = 1e-6 * (trace / static_cast<double>(P) + 1.0);
        for (int r = 0; r < P; ++r) R_ptr[static_cast<size_t>(r) * P_u + static_cast<size_t>(r)] += ridge;

        std::vector<double> sol;
        if (!cholesky_solve_spd(tl_R, tl_rhs, P, sol)) return false;

        // Stage 2: Optional Huber/L1 IRLS passes using unit-stride reversed regressor layout.
        if (irls_iters > 0 && P <= 32) {
            thread_local std::vector<double> tl_a_rev;
            thread_local std::vector<double> tl_err;
            thread_local std::vector<double> tl_Gw;
            thread_local std::vector<double> tl_rw;
            tl_a_rev.resize(P_u);
            for (int j = 0; j < P; ++j)
                tl_a_rev[P_u - size_t{1} - static_cast<size_t>(j)] = sol[static_cast<size_t>(j)];
            tl_err.resize(static_cast<size_t>(n_rows));
            tl_Gw.resize(P_u * P_u);
            tl_rw.resize(P_u);

            for (int it = 0; it < irls_iters; ++it) {
                int const irls_step = (irls_iters == 1 && n_rows > 8192) ? 2 : 1;
                int cnt_e = 0;
                double const sum_abs =
                    irls_eval_err_f64(xf, xf + P, 1.0, n_rows, irls_step, P, tl_a_rev.data(), tl_err.data(), cnt_e);
                double const eps = std::max(0.5, 0.25 * (sum_abs / static_cast<double>(std::max(1, cnt_e))));
                std::fill(tl_Gw.begin(), tl_Gw.end(), 0.0);
                std::fill(tl_rw.begin(), tl_rw.end(), 0.0);
                irls_accum_gram_f64(xf, xf + P, 1.0, tl_err.data(), n_rows, irls_step, P, eps, tl_Gw.data(),
                                    tl_rw.data());
                double tr_w = 0.0;
                for (int r = 0; r < P; ++r) {
                    size_t const ru = static_cast<size_t>(r);
                    for (int c = 0; c < r; ++c)
                        tl_Gw[ru * P_u + static_cast<size_t>(c)] = tl_Gw[static_cast<size_t>(c) * P_u + ru];
                    tr_w += tl_Gw[ru * P_u + ru];
                }
                double const rw_ridge = 1e-6 * (tr_w / static_cast<double>(P) + 1.0);
                for (int r = 0; r < P; ++r) tl_Gw[static_cast<size_t>(r) * P_u + static_cast<size_t>(r)] += rw_ridge;
                std::vector<double> sol_rev;
                count_lpc_search_macs(
                    static_cast<uint64_t>(cnt_e) *
                    (static_cast<uint64_t>(P) + static_cast<uint64_t>(P) * (static_cast<uint64_t>(P) + 3ULL) / 2ULL));
                if (!cholesky_solve_spd(tl_Gw, tl_rw, P, sol_rev)) break;
                tl_a_rev.swap(sol_rev);
                if (it == 0 && c_lag_pass1_out != nullptr) {
                    c_lag_pass1_out->resize(P_u);
                    for (int j = 0; j < P; ++j) {
                        (*c_lag_pass1_out)[static_cast<size_t>(j)] = tl_a_rev[P_u - size_t{1} - static_cast<size_t>(j)];
                    }
                }
            }
            for (int j = 0; j < P; ++j)
                sol[static_cast<size_t>(j)] = tl_a_rev[P_u - size_t{1} - static_cast<size_t>(j)];
        }

        c_lag_out = std::move(sol);
        return true;
    }

    // Coordinate-descent PARCOR polish (leading + dominant tail taps) + RD 4-tap group-width squeezing.
    void polish_parcor_codes(const int64_t *full_x, int pos, int sf_len, std::vector<int32_t> &q, uint8_t grid_mode,
                             int qbits, int dshift, const RangeClamp &clamp, int max_polish_taps, int passes,
                             bool use_ggd_cost, std::vector<int64_t> &best_e1, double &best_rd, double tap_weight,
                             const PreparedLpcInput *prep, bool defer_initial_e1) {
        int const P = static_cast<int>(q.size());
        if (P == 0 || sf_len < 64) {
            if (defer_initial_e1 && P > 0) {
                ExpandedLpc win_lpc;
                expand_parcor_levinson(q, grid_mode, pos == 0, win_lpc, qbits);
                apply_expanded_lpc_fwd_at(full_x, pos, sf_len, win_lpc, dshift, clamp, best_e1.data(), prep);
            }
            return;
        }
        PreparedLpcInput local_prep;
        int const need_base = std::max(0, pos - P);
        if (prep == nullptr || prep->dshift != dshift || prep->base > need_base || prep->end < pos + sf_len) {
            local_prep = prepare_lpc_input(full_x, need_base, pos + sf_len, dshift);
            prep = &local_prep;
        }

        auto res_cost_bits = [&](const int64_t *r) -> double {
            return use_ggd_cost ? (static_cast<double>(rans::quick_ggd_bytes(r, sf_len)) * 8.0)
                                : rans::estimate_residual_bits(r, sf_len);
        };

        std::vector<int64_t> tmp_e1;
        if (use_ggd_cost) tmp_e1.resize(static_cast<size_t>(sf_len));
        bool dirty_best_e1 = defer_initial_e1 && !use_ggd_cost;
        ExpandedLpc exp_lpc;
        ExpandedLpc exp_lpc_alt;
        ExpandedLpc base_prog_lpc;
        alignas(32) int64_t base_r[kMaxLpcOrder]{};
        int base_r_len = 0;
        bool base_r_valid = false;
        const std::vector<std::array<int32_t, kMaxLpcOrder>> *rprog = (pos == 0) ? &base_prog_lpc.prog_rev : nullptr;
        auto refresh_base_prog = [&]() {
            if (pos != 0) return;
            base_prog_lpc.prog_rev.reserve(kMaxLpcOrder);
            base_r_valid = false;
            base_r_len = 0;
            if (try_expand_parcor_levinson_impl(q, grid_mode, true, base_prog_lpc, qbits, nullptr, nullptr, 0,
                                                nullptr)) {
                int const lim = std::min(sf_len, base_prog_lpc.order);
                if (lim > 0 && apply_expanded_lpc_fwd_at(full_x, 0, lim, base_prog_lpc, dshift, clamp, base_r, prep)) {
                    base_r_len = lim;
                    base_r_valid = true;
                }
            }
        };
        if (pos == 0) refresh_base_prog();
        double const dsh_hdr_bits = (dshift > 0) ? 8.0 : 0.0;

        LpcProbeLayout const probe = make_lpc_probe_layout(sf_len, 8, max_polish_taps < 20);
        std::vector<int64_t> probe_best;
        std::vector<int64_t> probe_tmp;
        double best_probe_bits = 0.0;
        double best_hdr_pen = 0.0;

        auto probe_cost_bits = [&](const int64_t *r) -> double {
            return use_ggd_cost ? (static_cast<double>(rans::quick_ggd_bytes(r, probe.total_samples)) * 8.0)
                                : rans::estimate_residual_bits(r, probe.total_samples);
        };
        auto refresh_probe_best = [&]() {
            extract_probe_from_full(best_e1.data(), probe, probe_best.data());
            best_probe_bits = probe_cost_bits(probe_best.data());
            int p_act = static_cast<int>(q.size());
            while (p_act > 0 && q[static_cast<size_t>(p_act) - size_t{1}] == 0) --p_act;
            best_hdr_pen = static_cast<double>(estimate_parcor_pack_bits(q, grid_mode)) + dsh_hdr_bits +
                           tap_weight * static_cast<double>(p_act);
        };
        if (probe.n_blocks > 0) {
            if (!use_ggd_cost && defer_initial_e1) {
                const ExpandedLpc *init_lpc = &exp_lpc;
                if (pos == 0 && base_prog_lpc.order > 0) {
                    init_lpc = &base_prog_lpc;
                } else {
                    expand_parcor_levinson(q, grid_mode, pos == 0, exp_lpc, qbits);
                }
                (void)eval_expanded_lpc_fwd_probe_bits_pre(full_x, pos, probe, *init_lpc, dshift, clamp, prep,
                                                           base_r_valid ? base_r : nullptr, base_r_len,
                                                           best_probe_bits);
                best_hdr_pen = static_cast<double>(estimate_parcor_pack_bits(q, grid_mode)) + dsh_hdr_bits +
                               tap_weight * static_cast<double>(init_lpc->order);
            } else {
                probe_best.resize(static_cast<size_t>(probe.total_samples));
                probe_tmp.resize(static_cast<size_t>(probe.total_samples));
                refresh_probe_best();
            }
        }

        auto eval_cur_q_pre = [&](const ExpandedLpc &cand_lpc, bool has_pre_probe, bool pre_probe_ok,
                                  double pre_probe_bits, double improve_margin, double probe_gate,
                                  bool has_pre_full = false, bool pre_full_ok = false, double pre_full_bits = 0.0,
                                  int safe_pre = 0) -> bool {
            double const cand_hdr = static_cast<double>(estimate_parcor_pack_bits(q, grid_mode)) + dsh_hdr_bits +
                                    tap_weight * static_cast<double>(cand_lpc.order);
            double cand_probe_bits = 0.0;
            const int64_t *pr_ptr = (safe_pre > 0) ? base_r : nullptr;
            if (probe.n_blocks > 0) {
                count_parcor_polish_cand(static_cast<uint64_t>(probe.total_samples) *
                                         static_cast<uint64_t>(cand_lpc.order));
                if (use_ggd_cost) {
                    if (!apply_expanded_lpc_fwd_probe(full_x, pos, probe, cand_lpc, dshift, clamp, probe_tmp.data(),
                                                      prep)) {
                        return false;
                    }
                    cand_probe_bits = probe_cost_bits(probe_tmp.data());
                } else if (has_pre_probe) {
                    if (!pre_probe_ok) return false;
                    cand_probe_bits = pre_probe_bits;
                } else {
                    if (!eval_expanded_lpc_fwd_probe_bits_pre(full_x, pos, probe, cand_lpc, dshift, clamp, prep, pr_ptr,
                                                              safe_pre, cand_probe_bits)) {
                        return false;
                    }
                }
                double const delta_probe =
                    (cand_probe_bits - best_probe_bits) * probe.scale + (cand_hdr - best_hdr_pen);
                if (delta_probe > probe_gate) return false;
                add_parcor_polish_macs(static_cast<uint64_t>(sf_len) * static_cast<uint64_t>(cand_lpc.order));
            } else {
                count_parcor_polish_cand(static_cast<uint64_t>(sf_len) * static_cast<uint64_t>(cand_lpc.order));
            }
            if (!use_ggd_cost) {
                double full_bits = 0.0;
                if (has_pre_full) {
                    if (!pre_full_ok) return false;
                    full_bits = pre_full_bits;
                } else if (probe.n_blocks == 0 && has_pre_probe) {
                    if (!pre_probe_ok) return false;
                    full_bits = pre_probe_bits;
                } else if (!eval_expanded_lpc_fwd_full_bits_pre(full_x, pos, sf_len, cand_lpc, dshift, clamp, prep,
                                                                pr_ptr, safe_pre, full_bits)) {
                    return false;
                }
                double const cand_rd = full_bits + cand_hdr;
                if (cand_rd + improve_margin < best_rd) {
                    best_rd = cand_rd;
                    if (probe.n_blocks > 0) {
                        best_probe_bits = cand_probe_bits;
                        best_hdr_pen = cand_hdr;
                    }
                    dirty_best_e1 = true;
                    if (pos == 0) refresh_base_prog();
                    return true;
                }
                return false;
            }
            if (!apply_expanded_lpc_fwd_at(full_x, pos, sf_len, cand_lpc, dshift, clamp, tmp_e1.data(), prep)) {
                return false;
            }
            double const cand_rd = res_cost_bits(tmp_e1.data()) + cand_hdr;
            if (cand_rd + improve_margin < best_rd) {
                best_rd = cand_rd;
                best_e1.swap(tmp_e1);
                if (probe.n_blocks > 0) refresh_probe_best();
                if (pos == 0) refresh_base_prog();
                return true;
            }
            return false;
        };
        auto eval_cur_q = [&](double improve_margin, double probe_gate, int safe_pre = 0) -> bool {
            return eval_cur_q_pre(exp_lpc, false, false, 0.0, improve_margin, probe_gate, false, false, 0.0, safe_pre);
        };

        double const p_gate =
            (max_polish_taps >= 20) ? std::max(8.0, 2.5 * probe.scale) : std::max(6.0, 1.5 * probe.scale);
        double const sq_gate = (max_polish_taps == 8) ? std::max(4.0, 0.75 * probe.scale) : p_gate;

        if (max_polish_taps > 0 && passes > 0) {
            int const k_lim = std::min(P, max_polish_taps);
            std::vector<int> tail_taps;
            if (k_lim < P) {
                std::vector<std::pair<int32_t, int>> tail;
                for (int m = k_lim; m < P; ++m) {
                    int32_t const mag = std::abs(q[static_cast<size_t>(m)]);
                    if (mag > 0) tail.push_back({mag, m});
                }
                std::stable_sort(tail.begin(), tail.end(), [](const auto &a, const auto &b) {
                    return (a.first != b.first) ? (a.first > b.first) : (a.second < b.second);
                });
                int const tail_take = std::min<int>((max_polish_taps >= 20) ? 8 : ((max_polish_taps == 8) ? 2 : 4),
                                                    static_cast<int>(tail.size()));
                tail_taps.reserve(static_cast<size_t>(tail_take));
                for (int k = 0; k < tail_take; ++k) tail_taps.push_back(tail[static_cast<size_t>(k)].second);
            }

            uint32_t q_epoch = 1u;
            std::array<uint32_t, kMaxLpcOrder> tried_m_epoch{};
            std::array<uint32_t, kMaxLpcOrder> tried_p_epoch{};

            auto try_tap_deltas = [&](int m, const LevinsonState *prefix) -> bool {
                size_t const ms = static_cast<size_t>(m);
                int32_t const orig = q[ms];
                int32_t const lim = parcor_code_limit(m, grid_mode);
                int32_t const nv_m = orig - 1;
                int32_t const nv_p = orig + 1;
                bool const in_m = (nv_m >= -lim && nv_m <= lim) && (tried_m_epoch[ms] != q_epoch);
                bool const in_p = (nv_p >= -lim && nv_p <= lim) && (tried_p_epoch[ms] != q_epoch);
                if (!in_m && !in_p) return false;
                if (!use_ggd_cost && in_m && in_p) {
                    q[ms] = nv_m;
                    bool const ex_m = try_expand_parcor_levinson_impl(q, grid_mode, pos == 0, exp_lpc, qbits, prefix,
                                                                      nullptr, 0, rprog);
                    q[ms] = nv_p;
                    bool const ex_p = try_expand_parcor_levinson_impl(q, grid_mode, pos == 0, exp_lpc_alt, qbits,
                                                                      prefix, nullptr, 0, rprog);
                    q[ms] = orig;
                    if (ex_m && ex_p) {
                        int const safe_pre =
                            (pos == 0 && base_r_valid)
                                ? std::min(m + 1, std::min(base_r_len, std::min(exp_lpc.order, exp_lpc_alt.order)))
                                : 0;
                        int const safe_m =
                            (pos == 0 && base_r_valid) ? std::min(m + 1, std::min(base_r_len, exp_lpc.order)) : 0;
                        int const safe_p =
                            (pos == 0 && base_r_valid) ? std::min(m + 1, std::min(base_r_len, exp_lpc_alt.order)) : 0;
                        const int64_t *pr_ptr = (safe_pre > 0) ? base_r : nullptr;
                        bool ok_m = false, ok_p = false;
                        double bits_m = 0.0, bits_p = 0.0;
                        bool has_full_pair = false, fok_m = false, fok_p = false;
                        double fbits_m = 0.0, fbits_p = 0.0;
                        if (probe.n_blocks > 0) {
                            eval_expanded_lpc_fwd_probe_bits_pair_pre(full_x, pos, probe, exp_lpc, exp_lpc_alt, dshift,
                                                                      clamp, prep, pr_ptr, safe_pre, ok_m, bits_m, ok_p,
                                                                      bits_p);
                            if (ok_m && ok_p) {
                                q[ms] = nv_m;
                                double const hdr_m = static_cast<double>(estimate_parcor_pack_bits(q, grid_mode)) +
                                                     dsh_hdr_bits + tap_weight * static_cast<double>(exp_lpc.order);
                                q[ms] = nv_p;
                                double const hdr_p = static_cast<double>(estimate_parcor_pack_bits(q, grid_mode)) +
                                                     dsh_hdr_bits + tap_weight * static_cast<double>(exp_lpc_alt.order);
                                q[ms] = orig;
                                bool const pass_m =
                                    ((bits_m - best_probe_bits) * probe.scale + (hdr_m - best_hdr_pen)) <= p_gate;
                                bool const pass_p =
                                    ((bits_p - best_probe_bits) * probe.scale + (hdr_p - best_hdr_pen)) <= p_gate;
                                if (pass_m && pass_p) {
                                    eval_expanded_lpc_fwd_full_bits_pair_pre(full_x, pos, sf_len, exp_lpc, exp_lpc_alt,
                                                                             dshift, clamp, prep, pr_ptr, safe_pre,
                                                                             fok_m, fbits_m, fok_p, fbits_p);
                                    has_full_pair = true;
                                }
                            }
                        } else {
                            eval_expanded_lpc_fwd_full_bits_pair_pre(full_x, pos, sf_len, exp_lpc, exp_lpc_alt, dshift,
                                                                     clamp, prep, pr_ptr, safe_pre, ok_m, bits_m, ok_p,
                                                                     bits_p);
                        }
                        q[ms] = nv_m;
                        if (eval_cur_q_pre(exp_lpc, true, ok_m, bits_m, 0.5, p_gate, has_full_pair, fok_m, fbits_m,
                                           safe_m)) {
                            ++q_epoch;
                            tried_p_epoch[ms] = q_epoch;
                            return true;
                        }
                        tried_m_epoch[ms] = q_epoch;
                        q[ms] = nv_p;
                        if (eval_cur_q_pre(exp_lpc_alt, true, ok_p, bits_p, 0.5, p_gate, has_full_pair, fok_p, fbits_p,
                                           safe_p)) {
                            ++q_epoch;
                            tried_m_epoch[ms] = q_epoch;
                            return true;
                        }
                        tried_p_epoch[ms] = q_epoch;
                        q[ms] = orig;
                        return false;
                    }
                    if (ex_m) {
                        int const safe_m =
                            (pos == 0 && base_r_valid) ? std::min(m + 1, std::min(base_r_len, exp_lpc.order)) : 0;
                        q[ms] = nv_m;
                        if (eval_cur_q(0.5, p_gate, safe_m)) {
                            ++q_epoch;
                            tried_p_epoch[ms] = q_epoch;
                            return true;
                        }
                        q[ms] = orig;
                    }
                    tried_m_epoch[ms] = q_epoch;
                    if (ex_p) {
                        int const safe_p =
                            (pos == 0 && base_r_valid) ? std::min(m + 1, std::min(base_r_len, exp_lpc_alt.order)) : 0;
                        q[ms] = nv_p;
                        if (eval_cur_q_pre(exp_lpc_alt, false, false, 0.0, 0.5, p_gate, false, false, 0.0, safe_p)) {
                            ++q_epoch;
                            tried_m_epoch[ms] = q_epoch;
                            return true;
                        }
                        q[ms] = orig;
                    }
                    tried_p_epoch[ms] = q_epoch;
                    return false;
                }
                for (int32_t delta : {-1, 1}) {
                    bool const is_neg = (delta < 0);
                    if (is_neg ? !in_m : !in_p) continue;
                    q[ms] = orig + delta;
                    if (!try_expand_parcor_levinson_impl(q, grid_mode, pos == 0, exp_lpc, qbits, prefix, nullptr, 0,
                                                         rprog)) {
                        q[ms] = orig;
                        if (is_neg)
                            tried_m_epoch[ms] = q_epoch;
                        else
                            tried_p_epoch[ms] = q_epoch;
                        continue;
                    }
                    int const safe_s =
                        (pos == 0 && base_r_valid) ? std::min(m + 1, std::min(base_r_len, exp_lpc.order)) : 0;
                    if (eval_cur_q(0.5, p_gate, safe_s)) {
                        ++q_epoch;
                        if (is_neg)
                            tried_p_epoch[ms] = q_epoch;
                        else
                            tried_m_epoch[ms] = q_epoch;
                        return true;
                    }
                    if (is_neg)
                        tried_m_epoch[ms] = q_epoch;
                    else
                        tried_p_epoch[ms] = q_epoch;
                    q[ms] = orig;
                }
                return false;
            };

            int min_tail = P;
            if (!tail_taps.empty()) {
                min_tail = *std::min_element(tail_taps.begin(), tail_taps.end());
            }
            LevinsonState tail_prefix{};
            for (int pass = 0; pass < passes; ++pass) {
                bool improved = false;
                int no_imp_streak = 0;
                LevinsonState lead_prefix{};
                bool lead_ok = true;
                for (int m = 0; m < k_lim; ++m) {
                    size_t const ms = static_cast<size_t>(m);
                    int32_t const orig_m = q[ms];
                    int32_t const lim_m = parcor_code_limit(m, grid_mode);
                    bool const need_m = (orig_m - 1 >= -lim_m && orig_m - 1 <= lim_m) && (tried_m_epoch[ms] != q_epoch);
                    bool const need_p = (orig_m + 1 >= -lim_m && orig_m + 1 <= lim_m) && (tried_p_epoch[ms] != q_epoch);
                    bool did_imp = false;
                    if (need_m || need_p) {
                        const LevinsonState *lp_ptr = nullptr;
                        if (lead_ok) {
                            if (advance_levinson_state_vec(q, grid_mode, m, lead_prefix)) {
                                lp_ptr = (lead_prefix.stage > 0) ? &lead_prefix : nullptr;
                            } else {
                                lead_ok = false;
                            }
                        }
                        did_imp = try_tap_deltas(m, lp_ptr);
                    }
                    if (did_imp) {
                        improved = true;
                        no_imp_streak = 0;
                    } else {
                        ++no_imp_streak;
                        int const streak_lim = (max_polish_taps >= 20) ? 6 : ((max_polish_taps == 8) ? 3 : 4);
                        if (m >= 4 && no_imp_streak >= streak_lim) break;
                    }
                }
                if (!tail_taps.empty()) {
                    const LevinsonState *tp_ptr = nullptr;
                    if (min_tail > 0) {
                        tail_prefix.stage = 0;
                        tail_prefix.max_bound = 0;
                        if (advance_levinson_state_vec(q, grid_mode, min_tail, tail_prefix)) {
                            tp_ptr = &tail_prefix;
                        }
                    }
                    for (int m : tail_taps) {
                        if (try_tap_deltas(m, tp_ptr)) improved = true;
                    }
                }
                if (!improved) break;
            }
        }

        auto prep_squeeze_group = [&](int g, int &cnt_out, int32_t saved_out[4], int32_t clamped_out[4]) -> bool {
            int const cnt = std::min(4, P - g);
            int max_bw = 0;
            for (int j = 0; j < cnt; ++j) {
                saved_out[j] = q[static_cast<size_t>(g) + static_cast<size_t>(j)];
                max_bw = std::max(max_bw, req_signed_bits(saved_out[j]));
            }
            if (max_bw == 0) return false;
            int const target_bw = (max_bw <= 2) ? 0 : (max_bw - 1);
            int touched_cnt = 0;
            for (int j = 0; j < cnt; ++j) {
                int32_t clamped = 0;
                if (target_bw >= 2) {
                    int32_t const lo = -(1 << (target_bw - 1));
                    int32_t const hi = (1 << (target_bw - 1)) - 1;
                    clamped = std::clamp(saved_out[j], lo, hi);
                }
                clamped_out[j] = clamped;
                if (clamped != saved_out[j]) {
                    int const max_sq_delta = (max_polish_taps == 8) ? 2 : 4;
                    if (std::abs(saved_out[j] - clamped) > max_sq_delta) return false;
                    ++touched_cnt;
                }
            }
            if (touched_cnt == 0) return false;
            cnt_out = cnt;
            return true;
        };

        LevinsonState grp_prefix{};
        bool grp_ok = true;
        if (!use_ggd_cost) {
            LevinsonState grp_prefix_1{};
            int g = 4;
            while (g < P) {
                int cnt0 = 0;
                int32_t saved0[4]{}, clamped0[4]{};
                if (!prep_squeeze_group(g, cnt0, saved0, clamped0)) {
                    g += 4;
                    continue;
                }
                const LevinsonState *gp0 = nullptr;
                if (grp_ok) {
                    if (advance_levinson_state_vec(q, grid_mode, g, grp_prefix)) {
                        gp0 = &grp_prefix;
                    } else {
                        grp_ok = false;
                    }
                }
                for (int j = 0; j < cnt0; ++j) q[static_cast<size_t>(g) + static_cast<size_t>(j)] = clamped0[j];
                bool const ex0 =
                    try_expand_parcor_levinson_impl(q, grid_mode, pos == 0, exp_lpc, qbits, gp0, nullptr, 0, rprog);
                for (int j = 0; j < cnt0; ++j) q[static_cast<size_t>(g) + static_cast<size_t>(j)] = saved0[j];
                if (!ex0) {
                    g += 4;
                    continue;
                }

                int g1 = g + 4;
                int cnt1 = 0;
                int32_t saved1[4]{}, clamped1[4]{};
                bool has_g1 = false;
                while (g1 < P) {
                    if (prep_squeeze_group(g1, cnt1, saved1, clamped1)) {
                        has_g1 = true;
                        break;
                    }
                    g1 += 4;
                }
                bool ex1 = false;
                bool grp1_ok = false;
                if (has_g1) {
                    const LevinsonState *gp1 = nullptr;
                    if (grp_ok) {
                        grp_prefix_1 = grp_prefix;
                        if (advance_levinson_state_vec(q, grid_mode, g1, grp_prefix_1)) {
                            gp1 = &grp_prefix_1;
                            grp1_ok = true;
                        }
                    }
                    for (int j = 0; j < cnt1; ++j) q[static_cast<size_t>(g1) + static_cast<size_t>(j)] = clamped1[j];
                    ex1 = try_expand_parcor_levinson_impl(q, grid_mode, pos == 0, exp_lpc_alt, qbits, gp1, nullptr, 0,
                                                          rprog);
                    for (int j = 0; j < cnt1; ++j) q[static_cast<size_t>(g1) + static_cast<size_t>(j)] = saved1[j];
                }
                if (has_g1 && ex1) {
                    int const safe_pre =
                        (pos == 0 && base_r_valid)
                            ? std::min(g + 1, std::min(base_r_len, std::min(exp_lpc.order, exp_lpc_alt.order)))
                            : 0;
                    int const safe_0 =
                        (pos == 0 && base_r_valid) ? std::min(g + 1, std::min(base_r_len, exp_lpc.order)) : 0;
                    int const safe_1 =
                        (pos == 0 && base_r_valid) ? std::min(g1 + 1, std::min(base_r_len, exp_lpc_alt.order)) : 0;
                    const int64_t *pr_ptr = (safe_pre > 0) ? base_r : nullptr;
                    bool ok0 = false, ok1 = false;
                    double bits0 = 0.0, bits1 = 0.0;
                    bool has_full_pair = false, fok0 = false, fok1 = false;
                    double fbits0 = 0.0, fbits1 = 0.0;
                    if (probe.n_blocks > 0) {
                        eval_expanded_lpc_fwd_probe_bits_pair_pre(full_x, pos, probe, exp_lpc, exp_lpc_alt, dshift,
                                                                  clamp, prep, pr_ptr, safe_pre, ok0, bits0, ok1,
                                                                  bits1);
                        if (ok0 && ok1) {
                            for (int j = 0; j < cnt0; ++j)
                                q[static_cast<size_t>(g) + static_cast<size_t>(j)] = clamped0[j];
                            double const hdr0 = static_cast<double>(estimate_parcor_pack_bits(q, grid_mode)) +
                                                dsh_hdr_bits + tap_weight * static_cast<double>(exp_lpc.order);
                            for (int j = 0; j < cnt0; ++j)
                                q[static_cast<size_t>(g) + static_cast<size_t>(j)] = saved0[j];
                            for (int j = 0; j < cnt1; ++j)
                                q[static_cast<size_t>(g1) + static_cast<size_t>(j)] = clamped1[j];
                            double const hdr1 = static_cast<double>(estimate_parcor_pack_bits(q, grid_mode)) +
                                                dsh_hdr_bits + tap_weight * static_cast<double>(exp_lpc_alt.order);
                            for (int j = 0; j < cnt1; ++j)
                                q[static_cast<size_t>(g1) + static_cast<size_t>(j)] = saved1[j];
                            bool const pass0 =
                                ((bits0 - best_probe_bits) * probe.scale + (hdr0 - best_hdr_pen)) <= sq_gate;
                            bool const pass1 =
                                ((bits1 - best_probe_bits) * probe.scale + (hdr1 - best_hdr_pen)) <= sq_gate;
                            if (pass0 && pass1) {
                                eval_expanded_lpc_fwd_full_bits_pair_pre(full_x, pos, sf_len, exp_lpc, exp_lpc_alt,
                                                                         dshift, clamp, prep, pr_ptr, safe_pre, fok0,
                                                                         fbits0, fok1, fbits1);
                                has_full_pair = true;
                            }
                        }
                    } else {
                        eval_expanded_lpc_fwd_full_bits_pair_pre(full_x, pos, sf_len, exp_lpc, exp_lpc_alt, dshift,
                                                                 clamp, prep, pr_ptr, safe_pre, ok0, bits0, ok1, bits1);
                    }
                    for (int j = 0; j < cnt0; ++j) q[static_cast<size_t>(g) + static_cast<size_t>(j)] = clamped0[j];
                    if (eval_cur_q_pre(exp_lpc, true, ok0, bits0, 0.0, sq_gate, has_full_pair, fok0, fbits0, safe_0)) {
                        g += 4;
                        continue;
                    }
                    for (int j = 0; j < cnt0; ++j) q[static_cast<size_t>(g) + static_cast<size_t>(j)] = saved0[j];
                    for (int j = 0; j < cnt1; ++j) q[static_cast<size_t>(g1) + static_cast<size_t>(j)] = clamped1[j];
                    if (!eval_cur_q_pre(exp_lpc_alt, true, ok1, bits1, 0.0, sq_gate, has_full_pair, fok1, fbits1,
                                        safe_1)) {
                        for (int j = 0; j < cnt1; ++j) q[static_cast<size_t>(g1) + static_cast<size_t>(j)] = saved1[j];
                    }
                    if (grp1_ok) {
                        grp_prefix = grp_prefix_1;
                        grp_ok = true;
                    }
                    g = g1 + 4;
                } else {
                    int const safe_0 =
                        (pos == 0 && base_r_valid) ? std::min(g + 1, std::min(base_r_len, exp_lpc.order)) : 0;
                    for (int j = 0; j < cnt0; ++j) q[static_cast<size_t>(g) + static_cast<size_t>(j)] = clamped0[j];
                    if (eval_cur_q(0.0, sq_gate, safe_0)) {
                        g += 4;
                    } else {
                        for (int j = 0; j < cnt0; ++j) q[static_cast<size_t>(g) + static_cast<size_t>(j)] = saved0[j];
                        g = has_g1 ? (g1 + 4) : P;
                    }
                }
            }
        } else {
            for (int g = 4; g < P; g += 4) {
                int cnt = 0;
                int32_t saved[4]{}, clamped_vals[4]{};
                if (!prep_squeeze_group(g, cnt, saved, clamped_vals)) continue;
                const LevinsonState *gp_ptr = nullptr;
                if (grp_ok) {
                    if (advance_levinson_state_vec(q, grid_mode, g, grp_prefix)) {
                        gp_ptr = &grp_prefix;
                    } else {
                        grp_ok = false;
                    }
                }
                for (int j = 0; j < cnt; ++j) q[static_cast<size_t>(g) + static_cast<size_t>(j)] = clamped_vals[j];
                if (!try_expand_parcor_levinson_impl(q, grid_mode, pos == 0, exp_lpc, qbits, gp_ptr, nullptr, 0,
                                                     rprog) ||
                    !eval_cur_q(0.0, sq_gate)) {
                    for (int j = 0; j < cnt; ++j) q[static_cast<size_t>(g) + static_cast<size_t>(j)] = saved[j];
                }
            }
        }
        if (dirty_best_e1) {
            ExpandedLpc win_lpc;
            expand_parcor_levinson(q, grid_mode, pos == 0, win_lpc, qbits);
            apply_expanded_lpc_fwd_at(full_x, pos, sf_len, win_lpc, dshift, clamp, best_e1.data(), prep);
        }
    }

} // namespace takx::detail
