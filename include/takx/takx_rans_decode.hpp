// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_RANS_DECODE_HPP
#define TAKX_RANS_DECODE_HPP

#include "takx/takx_rans_models.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <vector>

namespace takx {
    namespace rans {

        // Templated zero-table-overhead residual decoder supporting both int32_t and int64_t buffers.
        // Modes 0..4 remain 100% backwards-compatible with TAK-X v2; Mode 5 (FastRans16) delivers
        // >2,000x RT single-threaded decode throughput with 8 GGD shapes and 1/8-octave precision.
        template <typename OutT>
        inline size_t decode_residuals_impl(std::span<const uint8_t> data, OutT *__restrict out, int len,
                                            const OutT *parent_res = nullptr) {
            if (data.empty()) throw std::runtime_error("TAK-X empty residual block");
            if (len <= 0) return 1u;

            auto const mode = static_cast<ResidualMode>(data[0]);
            size_t off = 1u;

            if (mode == ResidualMode::AllZero) {
                std::memset(out, 0, static_cast<size_t>(len) * sizeof(OutT));
                return off;
            }
            if (mode == ResidualMode::Constant) {
                if (data.size() - off < 8u) throw std::runtime_error("TAK-X truncated constant residual");
                int64_t const v = static_cast<int64_t>(read_u64_le(data.data() + off));
                OutT const ov = static_cast<OutT>(v);
                for (int i = 0; i < len; ++i) out[i] = ov;
                return off + 8u;
            }
            if (mode == ResidualMode::GolombRice) {
                if (off >= data.size()) throw std::runtime_error("TAK-X truncated Rice header");
                int const k = static_cast<int>(data[off++]);
                if (k > 31) throw std::runtime_error("TAK-X invalid Rice parameter");
                FastBitReader br(data.subspan(off));
                for (int i = 0; i < len; ++i) {
                    uint32_t const q = br.read_unary_zeros(4096u);
                    uint64_t const rem_bits = br.read_bits(k);
                    uint64_t const u = (static_cast<uint64_t>(q) << k) | rem_bits;
                    out[i] = static_cast<OutT>(zigzag_decode(u));
                }
                return off + br.bytes_consumed();
            }
            if (mode == ResidualMode::Rans1Ctx) {
                DecodeLut2048 lut0;
                off = read_freq_table(data, off, lut0);
                if (data.size() - off < 19u) throw std::runtime_error("TAK-X truncated Rans1Ctx header");
                uint32_t const rans_bytes = read_u24_le(data.data() + off);
                off += 3u;
                std::array<uint32_t, 4> state{};
                for (int l = 0; l < 4; ++l) {
                    state[static_cast<size_t>(l)] = read_u32_le(data.data() + off + static_cast<size_t>(l) * 4u);
                    if (state[static_cast<size_t>(l)] < kRansL) {
                        throw std::runtime_error("TAK-X invalid Rans1Ctx initial state");
                    }
                }
                off += 16u;
                if (static_cast<size_t>(rans_bytes) > data.size() - off) {
                    throw std::runtime_error("TAK-X truncated Rans1Ctx payload");
                }
                size_t const extra_bytes = data.size() - off - static_cast<size_t>(rans_bytes);
                const uint8_t *rptr = data.data() + off;
                const uint8_t *const rend = rptr + rans_bytes;
                FastBitReader extra_br(data.subspan(off + rans_bytes, extra_bytes));

                auto rans_get = [&](uint32_t &st) -> uint8_t {
                    uint32_t const slot = lut0.slots[st & (kProbScale - 1u)];
                    uint8_t const sym = static_cast<uint8_t>(slot & 0xFFu);
                    uint32_t const freq = ((slot >> 8) & 0x7FFu) + 1u;
                    uint32_t const bias = slot >> 19;
                    st = freq * (st >> kProbBits) + bias;
                    while (st < kRansL) {
                        if (rptr >= rend) [[unlikely]]
                            throw std::runtime_error("TAK-X Rans1Ctx underrun");
                        st = (st << 8) | static_cast<uint32_t>(*rptr++);
                    }
                    return sym;
                };

                int const base_len = len / 4;
                int const rem = len - 4 * base_len;
                for (int k = 0; k < base_len; ++k) {
                    for (int l = 0; l < 4; ++l) {
                        uint8_t const sym = rans_get(state[static_cast<size_t>(l)]);
                        uint8_t const nb = token_extra_bits(sym);
                        uint64_t const ex = (nb > 0u) ? extra_br.read_bits(nb) : 0ULL;
                        out[l * base_len + k] = static_cast<OutT>(zigzag_decode(decode_token(sym, ex)));
                    }
                }
                for (int r = 0; r < rem; ++r) {
                    uint8_t const sym = rans_get(state[3]);
                    uint8_t const nb = token_extra_bits(sym);
                    uint64_t const ex = (nb > 0u) ? extra_br.read_bits(nb) : 0ULL;
                    out[4 * base_len + r] = static_cast<OutT>(zigzag_decode(decode_token(sym, ex)));
                }
                return data.size();
            }
            if (mode == ResidualMode::ParametricGgdRans) {
                if (off >= data.size()) throw std::runtime_error("TAK-X truncated ParametricGgdRans flags");
                uint8_t const flags = data[off++];
                if ((flags & 0xC0u) != 0u) throw std::runtime_error("TAK-X invalid ParametricGgdRans reserved flags");
                int const shape = static_cast<int>(flags & 0x03u);
                int const seg_idx = static_cast<int>((flags >> 2) & 0x03u);
                uint8_t const mod_mode = static_cast<uint8_t>((flags >> 4) & 0x03u);
                if (mod_mode > 2u) throw std::runtime_error("TAK-X invalid ParametricGgdRans mod_mode");

                uint8_t par_gain = 64u;
                if (mod_mode == 2u) {
                    if (parent_res == nullptr) {
                        throw std::runtime_error("TAK-X cross-channel ParametricGgdRans missing parent channel");
                    }
                    if (off >= data.size()) throw std::runtime_error("TAK-X truncated ParametricGgdRans par_gain");
                    par_gain = data[off++];
                    if (par_gain == 0u) throw std::runtime_error("TAK-X invalid zero par_gain");
                }

                if (data.size() - off < 2u) throw std::runtime_error("TAK-X truncated ParametricGgdRans meta len");
                uint16_t const meta_bytes = read_u16_le(data.data() + off);
                off += 2u;
                if (static_cast<size_t>(meta_bytes) + 19u > data.size() - off) {
                    throw std::runtime_error("TAK-X truncated ParametricGgdRans stream header");
                }

                int const seg_shift = 5 + (seg_idx & 3);
                int const seg_len = 1 << seg_shift;
                int const num_segs = (len + seg_len - 1) >> seg_shift;
                std::vector<uint8_t> seg_m(static_cast<size_t>(num_segs));
                {
                    FastBitReader mbr(data.subspan(off, meta_bytes));
                    int cur_m = static_cast<int>(mbr.read_bits(7));
                    if (cur_m > 115) throw std::runtime_error("TAK-X invalid ParametricGgdRans init mode");
                    seg_m[0] = static_cast<uint8_t>(cur_m);
                    for (int b = 1; b < num_segs; ++b) {
                        if (mbr.read_bits(1) == 1ULL) {
                            // stay
                        } else if (mbr.read_bits(1) == 1ULL) {
                            int const neg = static_cast<int>(mbr.read_bits(1));
                            cur_m += neg ? -1 : 1;
                        } else if (mbr.read_bits(1) == 1ULL) {
                            int const neg = static_cast<int>(mbr.read_bits(1));
                            cur_m += neg ? -2 : 2;
                        } else if (mbr.read_bits(1) == 1ULL) {
                            uint32_t const sub = static_cast<uint32_t>(mbr.read_bits(2));
                            int const mag = 3 + static_cast<int>(sub & 1u);
                            cur_m += ((sub & 2u) != 0u) ? -mag : mag;
                        } else {
                            cur_m = static_cast<int>(mbr.read_bits(7));
                        }
                        if (cur_m < 0 || cur_m > 115) {
                            throw std::runtime_error("TAK-X invalid ParametricGgdRans mode transition");
                        }
                        seg_m[static_cast<size_t>(b)] = static_cast<uint8_t>(cur_m);
                    }
                }
                off += meta_bytes;

                uint32_t const rans_bytes = read_u24_le(data.data() + off);
                off += 3u;
                std::array<uint32_t, 4> state{};
                for (int l = 0; l < 4; ++l) {
                    state[static_cast<size_t>(l)] = read_u32_le(data.data() + off + static_cast<size_t>(l) * 4u);
                    if (state[static_cast<size_t>(l)] < kRansL) {
                        throw std::runtime_error("TAK-X invalid ParametricGgdRans initial state");
                    }
                }
                off += 16u;
                if (static_cast<size_t>(rans_bytes) > data.size() - off) {
                    throw std::runtime_error("TAK-X truncated ParametricGgdRans payload");
                }
                const uint8_t *rptr = data.data() + off;
                const uint8_t *const rend = rptr + rans_bytes;
                const uint8_t *eptr = rend;
                const uint8_t *const eend = data.data() + data.size();
                uint64_t eb_buf = 0;
                int eb_avail = 0;

                auto safe_eb32 = [&](int nbits) -> uint64_t {
                    if (nbits <= 0) return 0ULL;
                    if (eb_avail < nbits) {
                        if ((eend - eptr) >= 8) {
                            uint64_t const next = read_u64_le(eptr);
                            int const bytes = (63 - eb_avail) >> 3;
                            int const bbits = bytes << 3;
                            eb_buf |= (next & ((1ULL << bbits) - 1ULL)) << eb_avail;
                            eptr += bytes;
                            eb_avail += bbits;
                        } else {
                            while (eb_avail <= 55 && eptr < eend) {
                                eb_buf |= static_cast<uint64_t>(*eptr++) << eb_avail;
                                eb_avail += 8;
                            }
                        }
                        if (eb_avail < nbits) [[unlikely]] {
                            throw std::runtime_error("TAK-X ParametricGgdRans bitstream truncated");
                        }
                    }
                    uint64_t const mask = (nbits == 32) ? 0xFFFFFFFFULL : ((1ULL << nbits) - 1ULL);
                    uint64_t const val = eb_buf & mask;
                    eb_buf >>= nbits;
                    eb_avail -= nbits;
                    return val;
                };
                auto safe_eb = [&](int nbits) -> uint64_t {
                    if (nbits <= 32) return safe_eb32(nbits);
                    uint64_t const lo = safe_eb32(32);
                    uint64_t const hi = safe_eb32(nbits - 32);
                    return lo | (hi << 32);
                };

                const auto &dec_bank_sh = get_param_ggd_dec_slots(shape);
                auto rans_get = [&](uint32_t &st, int li) -> uint8_t {
                    uint32_t const slot = dec_bank_sh[static_cast<size_t>(li)][st & (kParamProbScale - 1u)];
                    uint8_t const sym = static_cast<uint8_t>(slot & 0xFFu);
                    uint32_t const freq = ((slot >> 8) & 0xFFFu) + 1u;
                    uint32_t const bias = slot >> 20;
                    st = freq * (st >> kParamProbBits) + bias;
                    while (st < kRansL) {
                        if (rptr >= rend) [[unlikely]]
                            throw std::runtime_error("TAK-X ParametricGgdRans underrun");
                        st = (st << 8) | static_cast<uint32_t>(*rptr++);
                    }
                    return sym;
                };

                int const base_len = len / 4;
                int const rem = len - 4 * base_len;
                std::array<uint64_t, 4> prev_qs{8ULL, 8ULL, 8ULL, 8ULL};

                if (mod_mode == 0u) {
                    std::vector<uint8_t> seg_kb(static_cast<size_t>(num_segs));
                    std::vector<uint8_t> seg_li(static_cast<size_t>(num_segs));
                    for (int b = 0; b < num_segs; ++b) {
                        int kb = 0, li = 0;
                        param_mode_to_kb_lut(seg_m[static_cast<size_t>(b)], kb, li);
                        seg_kb[static_cast<size_t>(b)] = static_cast<uint8_t>(kb);
                        seg_li[static_cast<size_t>(b)] = static_cast<uint8_t>(li);
                    }
                    uint32_t s0 = state[0], s1 = state[1], s2 = state[2], s3 = state[3];
                    auto decode_fast = [&](uint32_t &st, int idx) {
                        int const seg = idx >> seg_shift;
                        int const kb = seg_kb[static_cast<size_t>(seg)];
                        int const li = seg_li[static_cast<size_t>(seg)];
                        uint8_t const sym = rans_get(st, li);
                        uint64_t q = 0;
                        if (sym < 32u) {
                            q = sym;
                        } else if (sym < 44u) {
                            uint32_t const tidx = static_cast<uint32_t>(sym - 32u);
                            int const nb = 4 + static_cast<int>(tidx >> 1);
                            q = ((2ULL | (tidx & 1u)) << nb) | safe_eb(nb);
                        } else {
                            int const bw = static_cast<int>(safe_eb(6)) + 1;
                            q = safe_eb(bw);
                        }
                        uint64_t const lo = (kb > 0) ? safe_eb(kb) : 0ULL;
                        out[idx] = static_cast<OutT>(zigzag_decode((q << kb) | lo));
                    };
                    int const o1 = base_len;
                    int const o2 = 2 * base_len;
                    int const o3 = 3 * base_len;
                    for (int k = 0; k < base_len; ++k) {
                        decode_fast(s0, k);
                        decode_fast(s1, o1 + k);
                        decode_fast(s2, o2 + k);
                        decode_fast(s3, o3 + k);
                    }
                    for (int r = 0; r < rem; ++r) decode_fast(s3, 4 * base_len + r);
                } else {
                    auto parent_q4_t = [&](int idx) noexcept -> uint64_t {
                        uint64_t const u0 = std::min<uint64_t>(
                            zigzag_encode(static_cast<int64_t>(parent_res[idx > 0 ? (idx - 1) : 0])), 1ULL << 36);
                        uint64_t const u1 =
                            std::min<uint64_t>(zigzag_encode(static_cast<int64_t>(parent_res[idx])), 1ULL << 36);
                        uint64_t const u2 = std::min<uint64_t>(
                            zigzag_encode(static_cast<int64_t>(parent_res[(idx + 1 < len) ? (idx + 1) : (len - 1)])),
                            1ULL << 36);
                        return (u0 + 2ULL * u1 + u2) << 2;
                    };
                    auto decode_mod = [&](int l, int idx) {
                        int const base_m = seg_m[static_cast<size_t>(idx >> seg_shift)];
                        uint64_t const scaled_pe =
                            (mod_mode == 2u) ? ((parent_q4_t(idx) * static_cast<uint64_t>(par_gain) + 32ULL) >> 6)
                                             : 0ULL;
                        int const m = modulate_param_mode(base_m, mod_mode, prev_qs[static_cast<size_t>(l)], scaled_pe);
                        int kb = 0, li = 0;
                        param_mode_to_kb_lut(m, kb, li);
                        uint8_t const sym = rans_get(state[static_cast<size_t>(l)], li);
                        uint64_t q = 0;
                        if (sym < 32u) {
                            q = sym;
                        } else if (sym < 44u) {
                            uint32_t const tidx = static_cast<uint32_t>(sym - 32u);
                            int const nb = 4 + static_cast<int>(tidx >> 1);
                            q = ((2ULL | (tidx & 1u)) << nb) | safe_eb(nb);
                        } else {
                            int const bw = static_cast<int>(safe_eb(6)) + 1;
                            q = safe_eb(bw);
                        }
                        uint64_t const lo = (kb > 0) ? safe_eb(kb) : 0ULL;
                        out[idx] = static_cast<OutT>(zigzag_decode((q << kb) | lo));
                        prev_qs[static_cast<size_t>(l)] =
                            (prev_qs[static_cast<size_t>(l)] + std::min<uint64_t>(q, 1024ULL) + 1ULL) >> 1;
                    };
                    for (int k = 0; k < base_len; ++k) {
                        for (int l = 0; l < 4; ++l) decode_mod(l, l * base_len + k);
                    }
                    for (int r = 0; r < rem; ++r) decode_mod(3, 4 * base_len + r);
                }

                return data.size();
            }
            if (mode == ResidualMode::FastRans16) {
                if (off >= data.size()) throw std::runtime_error("TAK-X truncated FastRans16 flags");
                uint8_t const flags = data[off++];
                if ((flags & 0x80u) != 0u) throw std::runtime_error("TAK-X invalid FastRans16 reserved flags");
                int const shape = static_cast<int>(flags & 0x07u);
                int const seg_idx = static_cast<int>((flags >> 3) & 0x03u);
                uint8_t const mod_mode = static_cast<uint8_t>((flags >> 5) & 0x03u);
                if (mod_mode > 2u) throw std::runtime_error("TAK-X invalid FastRans16 mod_mode");

                uint8_t par_gain = 64u;
                if (mod_mode == 2u) {
                    if (parent_res == nullptr) {
                        throw std::runtime_error("TAK-X cross-channel FastRans16 missing parent channel");
                    }
                    if (off >= data.size()) throw std::runtime_error("TAK-X truncated FastRans16 par_gain");
                    par_gain = data[off++];
                    if (par_gain == 0u) throw std::runtime_error("TAK-X invalid zero FastRans16 par_gain");
                }

                if (data.size() - off < 2u) throw std::runtime_error("TAK-X truncated FastRans16 meta len");
                uint16_t const meta_bytes = read_u16_le(data.data() + off);
                off += 2u;
                if (static_cast<size_t>(meta_bytes) + 19u > data.size() - off) {
                    throw std::runtime_error("TAK-X truncated FastRans16 stream header");
                }

                int const seg_shift = 4 + (seg_idx & 3); // 16, 32, 64, 128
                int const seg_len = 1 << seg_shift;
                int const num_segs = (len + seg_len - 1) >> seg_shift;
                // Stack-allocate up to 1024 segments (covers 16k..128k samples without heap allocation).
                uint8_t seg_m_stack[1024];
                std::vector<uint8_t> seg_m_heap;
                uint8_t *seg_m = seg_m_stack;
                if (num_segs > 1024) {
                    seg_m_heap.resize(static_cast<size_t>(num_segs));
                    seg_m = seg_m_heap.data();
                }
                {
                    FastBitReader mbr(data.subspan(off, meta_bytes));
                    int cur_m = static_cast<int>(mbr.read_bits(8));
                    seg_m[0] = static_cast<uint8_t>(cur_m);
                    for (int b = 1; b < num_segs; ++b) {
                        if (mbr.read_bits(1) == 1ULL) {
                            // stay
                        } else if (mbr.read_bits(1) == 1ULL) {
                            int const neg = static_cast<int>(mbr.read_bits(1));
                            cur_m += neg ? -1 : 1;
                        } else if (mbr.read_bits(1) == 1ULL) {
                            int const neg = static_cast<int>(mbr.read_bits(1));
                            cur_m += neg ? -2 : 2;
                        } else if (mbr.read_bits(1) == 1ULL) {
                            int const neg = static_cast<int>(mbr.read_bits(1));
                            int const mag = 3 + static_cast<int>(mbr.read_bits(2));
                            cur_m += neg ? -mag : mag;
                        } else {
                            cur_m = static_cast<int>(mbr.read_bits(8));
                        }
                        if (cur_m < 0 || cur_m > 255) {
                            throw std::runtime_error("TAK-X invalid FastRans16 mode transition");
                        }
                        seg_m[b] = static_cast<uint8_t>(cur_m);
                    }
                }
                off += meta_bytes;

                uint32_t const rans_words = read_u24_le(data.data() + off);
                off += 3u;
                size_t const rans_bytes = static_cast<size_t>(rans_words) * 2u;
                uint32_t s0 = read_u32_le(data.data() + off + 0u);
                uint32_t s1 = read_u32_le(data.data() + off + 4u);
                uint32_t s2 = read_u32_le(data.data() + off + 8u);
                uint32_t s3 = read_u32_le(data.data() + off + 12u);
                if (s0 < kRans16L || s1 < kRans16L || s2 < kRans16L || s3 < kRans16L) {
                    throw std::runtime_error("TAK-X invalid FastRans16 initial state");
                }
                off += 16u;
                if (rans_bytes > data.size() - off) {
                    throw std::runtime_error("TAK-X truncated FastRans16 payload");
                }

                const uint8_t *rptr = data.data() + off;
                const uint8_t *const rend = rptr + rans_bytes;
                const uint8_t *eptr = rend;
                const uint8_t *const eend = data.data() + data.size();
                uint64_t eb_buf = 0;
                int eb_avail = 0;

                auto safe_eb32 = [&](int nbits) -> uint64_t {
                    if (nbits <= 0) return 0ULL;
                    if (eb_avail < nbits) {
                        if ((eend - eptr) >= 8) {
                            uint64_t const next = read_u64_le(eptr);
                            int const bytes = (63 - eb_avail) >> 3;
                            int const bbits = bytes << 3;
                            eb_buf |= (next & ((1ULL << bbits) - 1ULL)) << eb_avail;
                            eptr += bytes;
                            eb_avail += bbits;
                        } else {
                            while (eb_avail <= 55 && eptr < eend) {
                                eb_buf |= static_cast<uint64_t>(*eptr++) << eb_avail;
                                eb_avail += 8;
                            }
                        }
                        if (eb_avail < nbits) [[unlikely]] {
                            throw std::runtime_error("TAK-X FastRans16 bitstream truncated");
                        }
                    }
                    uint64_t const mask = (nbits == 32) ? 0xFFFFFFFFULL : ((1ULL << nbits) - 1ULL);
                    uint64_t const val = eb_buf & mask;
                    eb_buf >>= nbits;
                    eb_avail -= nbits;
                    return val;
                };
                auto safe_eb = [&](int nbits) -> uint64_t {
                    if (nbits <= 32) return safe_eb32(nbits);
                    uint64_t const lo = safe_eb32(32);
                    uint64_t const hi = safe_eb32(nbits - 32);
                    return lo | (hi << 32);
                };

                auto safe_rans16 = [&](uint32_t &st, const uint32_t *lut) -> uint32_t {
                    uint32_t const slot = lut[st & (kFastProbScale - 1u)];
                    uint32_t const sym = slot & 31u;
                    uint32_t const freq = ((slot >> 5) & 2047u) + 1u;
                    uint32_t const bias = slot >> 16;
                    st = freq * (st >> kFastProbBits) + bias;
                    if (st < kRans16L) {
                        if ((rend - rptr) < 2) [[unlikely]]
                            throw std::runtime_error("TAK-X FastRans16 underrun");
                        st = (st << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                        rptr += 2;
                    }
                    return sym;
                };

                auto safe_finish = [&](uint32_t sym, int kb) -> OutT {
                    uint64_t q = 0;
                    if (sym < 16u) {
                        q = sym;
                    } else if (sym < 24u) {
                        uint32_t const tidx = sym - 16u;
                        int const nb = 3 + static_cast<int>(tidx >> 1);
                        q = ((2ULL | (tidx & 1u)) << nb) | safe_eb(nb);
                    } else {
                        int const bw = static_cast<int>(safe_eb(6)) + 1;
                        q = safe_eb(bw);
                    }
                    uint64_t const lo = (kb > 0) ? safe_eb(kb) : 0ULL;
                    uint64_t const mag = (q << kb) | lo;
                    uint64_t const neg = (mag != 0ULL) ? safe_eb(1) : 0ULL;
                    return static_cast<OutT>((mag ^ (0ULL - neg)) + neg);
                };

                const auto &dec_bank = get_fast_ggd_dec_slots(shape);

                if (mod_mode == 0u) {
                    // Segment-hoisted 4-way contiguous 16-bit-renorm loop.
                    // All 4 lanes share one 8 KiB L1-resident LUT across the entire segment.
                    for (int b = 0; b < num_segs; ++b) {
                        int const seg_s0 = b << seg_shift;
                        int const seg_s1 = std::min(len, seg_s0 + seg_len);
                        int kb = 0, li = 0;
                        fast_mode_to_kb_lut(static_cast<int>(seg_m[b]), kb, li);
                        const uint32_t *__restrict lut = dec_bank[static_cast<size_t>(li)].data();
                        uint64_t const lo_mask = (1ULL << kb) - 1ULL;

                        int i = seg_s0;
                        for (; i + 3 < seg_s1 && (rend - rptr) >= 8 && (eend - eptr) >= 32; i += 4) {
                            uint32_t const sl0 = lut[s0 & 2047u];
                            uint32_t const sl1 = lut[s1 & 2047u];
                            uint32_t const sl2 = lut[s2 & 2047u];
                            uint32_t const sl3 = lut[s3 & 2047u];
                            s0 = (((sl0 >> 5) & 2047u) + 1u) * (s0 >> 11) + (sl0 >> 16);
                            s1 = (((sl1 >> 5) & 2047u) + 1u) * (s1 >> 11) + (sl1 >> 16);
                            s2 = (((sl2 >> 5) & 2047u) + 1u) * (s2 >> 11) + (sl2 >> 16);
                            s3 = (((sl3 >> 5) & 2047u) + 1u) * (s3 >> 11) + (sl3 >> 16);
                            if (s0 < kRans16L) {
                                s0 = (s0 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s1 < kRans16L) {
                                s1 = (s1 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s2 < kRans16L) {
                                s2 = (s2 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s3 < kRans16L) {
                                s3 = (s3 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }

                            uint32_t const y0 = sl0 & 31u;
                            uint32_t const y1 = sl1 & 31u;
                            uint32_t const y2 = sl2 & 31u;
                            uint32_t const y3 = sl3 & 31u;

                            if (((y0 < 24u) & (y1 < 24u) & (y2 < 24u) & (y3 < 24u)) != 0) [[likely]] {
                                auto fast_finish_noesc = [&](uint32_t sym) noexcept -> OutT {
                                    if (eb_avail < 37) {
                                        int const bytes = (63 - eb_avail) >> 3;
                                        uint64_t const next = read_u64_le(eptr);
                                        int const bbits = bytes << 3;
                                        eb_buf |= (next & ((1ULL << bbits) - 1ULL)) << eb_avail;
                                        eptr += bytes;
                                        eb_avail += bbits;
                                    }
                                    uint64_t q = sym;
                                    if (sym >= 16u) [[unlikely]] {
                                        uint32_t const tidx = sym - 16u;
                                        int const nb = 3 + static_cast<int>(tidx >> 1);
                                        uint64_t const ex = eb_buf & ((1ULL << nb) - 1ULL);
                                        eb_buf >>= nb;
                                        eb_avail -= nb;
                                        q = ((2ULL | (tidx & 1u)) << nb) | ex;
                                    }
                                    uint64_t const lo = eb_buf & lo_mask;
                                    eb_buf >>= kb;
                                    eb_avail -= kb;
                                    uint64_t const mag = (q << kb) | lo;
                                    uint64_t const nz = static_cast<uint64_t>(mag != 0ULL);
                                    uint64_t const neg = eb_buf & nz;
                                    eb_buf >>= nz;
                                    eb_avail -= static_cast<int>(nz);
                                    return static_cast<OutT>((mag ^ (0ULL - neg)) + neg);
                                };
                                out[i + 0] = fast_finish_noesc(y0);
                                out[i + 1] = fast_finish_noesc(y1);
                                out[i + 2] = fast_finish_noesc(y2);
                                out[i + 3] = fast_finish_noesc(y3);
                            } else {
                                out[i + 0] = safe_finish(y0, kb);
                                out[i + 1] = safe_finish(y1, kb);
                                out[i + 2] = safe_finish(y2, kb);
                                out[i + 3] = safe_finish(y3, kb);
                            }
                        }

                        uint32_t st_arr[4] = {s0, s1, s2, s3};
                        for (; i < seg_s1; ++i) {
                            uint32_t const sym = safe_rans16(st_arr[i & 3], lut);
                            out[i] = safe_finish(sym, kb);
                        }
                        s0 = st_arr[0];
                        s1 = st_arr[1];
                        s2 = st_arr[2];
                        s3 = st_arr[3];
                    }
                } else if (mod_mode == 1u) {
                    uint32_t e0 = 4u, e1 = 4u, e2 = 4u, e3 = 4u;
                    auto finish_noesc_kb = [&](uint32_t sym, int kb, uint64_t &q_out) noexcept -> OutT {
                        if (eb_avail < 37) {
                            int const bytes = (63 - eb_avail) >> 3;
                            uint64_t const next = read_u64_le(eptr);
                            int const bbits = bytes << 3;
                            eb_buf |= (next & ((1ULL << bbits) - 1ULL)) << eb_avail;
                            eptr += bytes;
                            eb_avail += bbits;
                        }
                        uint64_t q = sym;
                        if (sym >= 16u) [[unlikely]] {
                            uint32_t const tidx = sym - 16u;
                            int const nb = 3 + static_cast<int>(tidx >> 1);
                            uint64_t const ex = eb_buf & ((1ULL << nb) - 1ULL);
                            eb_buf >>= nb;
                            eb_avail -= nb;
                            q = ((2ULL | (tidx & 1u)) << nb) | ex;
                        }
                        q_out = q;
                        uint64_t const lo = eb_buf & ((1ULL << kb) - 1ULL);
                        eb_buf >>= kb;
                        eb_avail -= kb;
                        uint64_t const mag = (q << kb) | lo;
                        uint64_t const nz = static_cast<uint64_t>(mag != 0ULL);
                        uint64_t const neg = eb_buf & nz;
                        eb_buf >>= nz;
                        eb_avail -= static_cast<int>(nz);
                        return static_cast<OutT>((mag ^ (0ULL - neg)) + neg);
                    };
                    auto safe_finish_q = [&](uint32_t sym, int kb, uint64_t &q_out) -> OutT {
                        uint64_t q = 0;
                        if (sym < 16u) {
                            q = sym;
                        } else if (sym < 24u) {
                            uint32_t const tidx = sym - 16u;
                            int const nb = 3 + static_cast<int>(tidx >> 1);
                            q = ((2ULL | (tidx & 1u)) << nb) | safe_eb(nb);
                        } else {
                            int const bw = static_cast<int>(safe_eb(6)) + 1;
                            q = safe_eb(bw);
                        }
                        q_out = q;
                        uint64_t const lo = (kb > 0) ? safe_eb(kb) : 0ULL;
                        uint64_t const mag = (q << kb) | lo;
                        uint64_t const neg = (mag != 0ULL) ? safe_eb(1) : 0ULL;
                        return static_cast<OutT>((mag ^ (0ULL - neg)) + neg);
                    };
                    for (int b = 0; b < num_segs; ++b) {
                        int const seg_s0 = b << seg_shift;
                        int const seg_s1 = std::min(len, seg_s0 + seg_len);
                        int const base_m = static_cast<int>(seg_m[b]);
                        int kb_tab[13];
                        const uint32_t *lut_tab[13];
                        for (uint32_t e = 0; e <= 12u; ++e) {
                            int kb = 0, li = 0;
                            fast_mode_to_kb_lut(modulate_fast_mode(base_m, 1u, e, 0ULL), kb, li);
                            kb_tab[e] = kb;
                            lut_tab[e] = dec_bank[static_cast<size_t>(li)].data();
                        }
                        int i = seg_s0;
                        for (; i + 3 < seg_s1 && (rend - rptr) >= 8 && (eend - eptr) >= 32; i += 4) {
                            uint32_t const idx0 = (e0 < 12u) ? e0 : 12u;
                            uint32_t const idx1 = (e1 < 12u) ? e1 : 12u;
                            uint32_t const idx2 = (e2 < 12u) ? e2 : 12u;
                            uint32_t const idx3 = (e3 < 12u) ? e3 : 12u;
                            int const kb0 = kb_tab[idx0], kb1 = kb_tab[idx1], kb2 = kb_tab[idx2], kb3 = kb_tab[idx3];

                            uint32_t const sl0 = lut_tab[idx0][s0 & 2047u];
                            uint32_t const sl1 = lut_tab[idx1][s1 & 2047u];
                            uint32_t const sl2 = lut_tab[idx2][s2 & 2047u];
                            uint32_t const sl3 = lut_tab[idx3][s3 & 2047u];
                            s0 = (((sl0 >> 5) & 2047u) + 1u) * (s0 >> 11) + (sl0 >> 16);
                            s1 = (((sl1 >> 5) & 2047u) + 1u) * (s1 >> 11) + (sl1 >> 16);
                            s2 = (((sl2 >> 5) & 2047u) + 1u) * (s2 >> 11) + (sl2 >> 16);
                            s3 = (((sl3 >> 5) & 2047u) + 1u) * (s3 >> 11) + (sl3 >> 16);
                            if (s0 < kRans16L) {
                                s0 = (s0 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s1 < kRans16L) {
                                s1 = (s1 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s2 < kRans16L) {
                                s2 = (s2 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s3 < kRans16L) {
                                s3 = (s3 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }

                            uint32_t const y0 = sl0 & 31u, y1 = sl1 & 31u, y2 = sl2 & 31u, y3 = sl3 & 31u;
                            uint64_t q0 = 0, q1 = 0, q2 = 0, q3 = 0;
                            if (((y0 < 24u) & (y1 < 24u) & (y2 < 24u) & (y3 < 24u)) != 0) [[likely]] {
                                out[i + 0] = finish_noesc_kb(y0, kb0, q0);
                                out[i + 1] = finish_noesc_kb(y1, kb1, q1);
                                out[i + 2] = finish_noesc_kb(y2, kb2, q2);
                                out[i + 3] = finish_noesc_kb(y3, kb3, q3);
                            } else {
                                out[i + 0] = safe_finish_q(y0, kb0, q0);
                                out[i + 1] = safe_finish_q(y1, kb1, q1);
                                out[i + 2] = safe_finish_q(y2, kb2, q2);
                                out[i + 3] = safe_finish_q(y3, kb3, q3);
                            }
                            e0 = (e0 + static_cast<uint32_t>(std::min<uint64_t>(q0, 512ULL)) + 1u) >> 1;
                            e1 = (e1 + static_cast<uint32_t>(std::min<uint64_t>(q1, 512ULL)) + 1u) >> 1;
                            e2 = (e2 + static_cast<uint32_t>(std::min<uint64_t>(q2, 512ULL)) + 1u) >> 1;
                            e3 = (e3 + static_cast<uint32_t>(std::min<uint64_t>(q3, 512ULL)) + 1u) >> 1;
                        }
                        uint32_t st_arr[4] = {s0, s1, s2, s3};
                        uint32_t ea[4] = {e0, e1, e2, e3};
                        for (; i < seg_s1; ++i) {
                            int const lane = i & 3;
                            uint32_t const idx = (ea[lane] < 12u) ? ea[lane] : 12u;
                            uint32_t const sym = safe_rans16(st_arr[lane], lut_tab[idx]);
                            uint64_t q = 0;
                            out[i] = safe_finish_q(sym, kb_tab[idx], q);
                            ea[lane] = (ea[lane] + static_cast<uint32_t>(std::min<uint64_t>(q, 512ULL)) + 1u) >> 1;
                        }
                        s0 = st_arr[0];
                        s1 = st_arr[1];
                        s2 = st_arr[2];
                        s3 = st_arr[3];
                        e0 = ea[0];
                        e1 = ea[1];
                        e2 = ea[2];
                        e3 = ea[3];
                    }
                } else {
                    // mod_mode == 2u: segment-hoisted 4-lane cross-channel parent envelope modulation.
                    auto finish_noesc_kb = [&](uint32_t sym, int kb) noexcept -> OutT {
                        if (eb_avail < 37) {
                            int const bytes = (63 - eb_avail) >> 3;
                            uint64_t const next = read_u64_le(eptr);
                            int const bbits = bytes << 3;
                            eb_buf |= (next & ((1ULL << bbits) - 1ULL)) << eb_avail;
                            eptr += bytes;
                            eb_avail += bbits;
                        }
                        uint64_t q = sym;
                        if (sym >= 16u) [[unlikely]] {
                            uint32_t const tidx = sym - 16u;
                            int const nb = 3 + static_cast<int>(tidx >> 1);
                            uint64_t const ex = eb_buf & ((1ULL << nb) - 1ULL);
                            eb_buf >>= nb;
                            eb_avail -= nb;
                            q = ((2ULL | (tidx & 1u)) << nb) | ex;
                        }
                        uint64_t const lo = eb_buf & ((1ULL << kb) - 1ULL);
                        eb_buf >>= kb;
                        eb_avail -= kb;
                        uint64_t const mag = (q << kb) | lo;
                        uint64_t const nz = static_cast<uint64_t>(mag != 0ULL);
                        uint64_t const neg = eb_buf & nz;
                        eb_buf >>= nz;
                        eb_avail -= static_cast<int>(nz);
                        return static_cast<OutT>((mag ^ (0ULL - neg)) + neg);
                    };
                    auto abs_par = [](OutT v) noexcept -> uint64_t {
                        int64_t const v64 = static_cast<int64_t>(v);
                        return std::min<uint64_t>(
                            (v64 < 0) ? (0ULL - static_cast<uint64_t>(v64)) : static_cast<uint64_t>(v64), 1ULL << 36);
                    };
                    uint64_t const pgain = static_cast<uint64_t>(par_gain);
                    for (int b = 0; b < num_segs; ++b) {
                        int const seg_s0 = b << seg_shift;
                        int const seg_s1 = std::min(len, seg_s0 + seg_len);
                        int const base_m = static_cast<int>(seg_m[b]);
                        uint64_t const ref_q4 = fast_mode_mu_q4(base_m);
                        uint64_t const t_hi4 = ref_q4 << 1;
                        uint64_t const t_hi2 = ref_q4 + (ref_q4 >> 1);
                        uint64_t const t_hi1 = ref_q4 + (ref_q4 >> 2);
                        uint64_t const t_lo1_rhs = ref_q4 << 1;
                        // Precompute the 7 possible (kb, lut) outcomes once per segment.
                        // Slots: 0=base, 1=+1, 2=+2, 3=+4, 4=-1, 5=-2, 6=-3
                        static constexpr int kDeltas[7] = {0, 1, 2, 4, -1, -2, -3};
                        int kb_tab[7];
                        const uint32_t *lut_tab[7];
                        for (int k = 0; k < 7; ++k) {
                            int const mk = std::clamp(base_m + kDeltas[k], 0, 255);
                            int kb = 0, li = 0;
                            fast_mode_to_kb_lut(mk, kb, li);
                            kb_tab[k] = kb;
                            lut_tab[k] = dec_bank[static_cast<size_t>(li)].data();
                        }
                        auto pick_slot = [&](uint64_t sp) noexcept -> int {
                            if (sp > t_hi1) {
                                if (sp > t_hi4) return 3;
                                return (sp > t_hi2) ? 2 : 1;
                            }
                            if (sp * 3ULL < t_lo1_rhs && base_m >= 4) {
                                if ((sp << 1) < ref_q4 && base_m >= 6) {
                                    return ((sp << 2) < ref_q4 && base_m >= 8) ? 6 : 5;
                                }
                                return 4;
                            }
                            return 0;
                        };

                        int i = seg_s0;
                        for (; i + 3 < seg_s1 && (rend - rptr) >= 8 && (eend - eptr) >= 32; i += 4) {
                            uint64_t p0, p1, p2, p3;
                            if (i > 0 && i + 4 < len) [[likely]] {
                                uint64_t const am1 = abs_par(parent_res[i - 1]);
                                uint64_t const a0 = abs_par(parent_res[i + 0]);
                                uint64_t const a1 = abs_par(parent_res[i + 1]);
                                uint64_t const a2 = abs_par(parent_res[i + 2]);
                                uint64_t const a3 = abs_par(parent_res[i + 3]);
                                uint64_t const a4 = abs_par(parent_res[i + 4]);
                                p0 = (((am1 + (a0 << 1) + a1) << 2) * pgain + 32ULL) >> 6;
                                p1 = (((a0 + (a1 << 1) + a2) << 2) * pgain + 32ULL) >> 6;
                                p2 = (((a1 + (a2 << 1) + a3) << 2) * pgain + 32ULL) >> 6;
                                p3 = (((a2 + (a3 << 1) + a4) << 2) * pgain + 32ULL) >> 6;
                            } else {
                                p0 = (fast_parent_env_q4_at(parent_res, len, i + 0) * pgain + 32ULL) >> 6;
                                p1 = (fast_parent_env_q4_at(parent_res, len, i + 1) * pgain + 32ULL) >> 6;
                                p2 = (fast_parent_env_q4_at(parent_res, len, i + 2) * pgain + 32ULL) >> 6;
                                p3 = (fast_parent_env_q4_at(parent_res, len, i + 3) * pgain + 32ULL) >> 6;
                            }
                            int const k0 = pick_slot(p0), k1 = pick_slot(p1), k2 = pick_slot(p2), k3 = pick_slot(p3);
                            int const kb0 = kb_tab[k0], kb1 = kb_tab[k1], kb2 = kb_tab[k2], kb3 = kb_tab[k3];

                            uint32_t const sl0 = lut_tab[k0][s0 & 2047u];
                            uint32_t const sl1 = lut_tab[k1][s1 & 2047u];
                            uint32_t const sl2 = lut_tab[k2][s2 & 2047u];
                            uint32_t const sl3 = lut_tab[k3][s3 & 2047u];
                            s0 = (((sl0 >> 5) & 2047u) + 1u) * (s0 >> 11) + (sl0 >> 16);
                            s1 = (((sl1 >> 5) & 2047u) + 1u) * (s1 >> 11) + (sl1 >> 16);
                            s2 = (((sl2 >> 5) & 2047u) + 1u) * (s2 >> 11) + (sl2 >> 16);
                            s3 = (((sl3 >> 5) & 2047u) + 1u) * (s3 >> 11) + (sl3 >> 16);
                            if (s0 < kRans16L) {
                                s0 = (s0 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s1 < kRans16L) {
                                s1 = (s1 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s2 < kRans16L) {
                                s2 = (s2 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }
                            if (s3 < kRans16L) {
                                s3 = (s3 << 16) | static_cast<uint32_t>(read_u16_le(rptr));
                                rptr += 2;
                            }

                            uint32_t const y0 = sl0 & 31u, y1 = sl1 & 31u, y2 = sl2 & 31u, y3 = sl3 & 31u;
                            if (((y0 < 24u) & (y1 < 24u) & (y2 < 24u) & (y3 < 24u)) != 0) [[likely]] {
                                out[i + 0] = finish_noesc_kb(y0, kb0);
                                out[i + 1] = finish_noesc_kb(y1, kb1);
                                out[i + 2] = finish_noesc_kb(y2, kb2);
                                out[i + 3] = finish_noesc_kb(y3, kb3);
                            } else {
                                out[i + 0] = safe_finish(y0, kb0);
                                out[i + 1] = safe_finish(y1, kb1);
                                out[i + 2] = safe_finish(y2, kb2);
                                out[i + 3] = safe_finish(y3, kb3);
                            }
                        }
                        uint32_t st_arr[4] = {s0, s1, s2, s3};
                        for (; i < seg_s1; ++i) {
                            uint64_t const sp = (fast_parent_env_q4_at(parent_res, len, i) * pgain + 32ULL) >> 6;
                            int const kk = pick_slot(sp);
                            uint32_t const sym = safe_rans16(st_arr[i & 3], lut_tab[kk]);
                            out[i] = safe_finish(sym, kb_tab[kk]);
                        }
                        s0 = st_arr[0];
                        s1 = st_arr[1];
                        s2 = st_arr[2];
                        s3 = st_arr[3];
                    }
                }
                return data.size();
            }

            throw std::runtime_error("TAK-X unknown residual entropy mode");
        }

        // Public int64_t residual decoder entry point.
        inline size_t decode_residuals(std::span<const uint8_t> data, int64_t *out, int len,
                                       const int64_t *parent_res = nullptr) {
            return decode_residuals_impl<int64_t>(data, out, len, parent_res);
        }

    } // namespace rans
} // namespace takx

#endif // TAKX_RANS_DECODE_HPP
