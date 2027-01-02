// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx_predictor_internal.hpp"

namespace takx::detail {

    // =========================================================================
    // Bit-Exact 32-Bit IEEE-754 Float Codec (Exponent-Conditioned Mantissa Tail)
    // =========================================================================
    std::vector<uint8_t> encode_float32_frame(const std::vector<std::vector<uint32_t>> &raw_bits, int n_samples,
                                              const TakxConfig &cfg, FrameStats *stats_out) {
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
        if (cfg.preset >= 4) {
            add_shift(peak_shift + 2);
            add_shift(peak_shift + 3);
            add_shift(peak_shift + 4);
            add_shift(peak_shift - 2);
        }

        struct Float32Layer {
            uint8_t mant_tz = 24u; // 24u = exact zero error.
            std::vector<uint8_t> tail_bits;
            std::vector<int64_t> hi_res;
        };

        auto quantize_with_shift = [&](int exp_shift, std::vector<std::vector<int64_t>> &q_out,
                                       std::vector<Float32Layer> &layers_out, double &err_bits_est,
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
                est += channel_cost(q_tmp[static_cast<size_t>(ch)].data(), n_samples, cfg.preset <= 0);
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

        rans::PlanWorkSlot flt_plan_slot{};
        if (stats_out != nullptr) {
            flt_plan_slot = {&stats_out->enc_work.rans_plan_calls, &stats_out->enc_work.rans_plan_ops};
        }
        rans::ScopedPlanWork const flt_plan_guard(stats_out != nullptr ? &flt_plan_slot : nullptr);
        for (int ch = 0; ch < channels; ++ch) {
            const auto &lay = best_layers[static_cast<size_t>(ch)];
            out.push_back(lay.mant_tz);
            if (lay.mant_tz >= 24u) continue;
            rans::push_u32_le(out, static_cast<uint32_t>(lay.tail_bits.size()));
            out.insert(out.end(), lay.tail_bits.begin(), lay.tail_bits.end());
            auto hi_bytes = rans::encode_residuals(lay.hi_res.data(), n_samples, cfg.preset, nullptr,
                                                   stats_out ? &stats_out->enc_work.rans_candidates : nullptr,
                                                   stats_out ? &stats_out->enc_work.rans_eval_samples : nullptr);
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
        ByteReader r(payload);
        if (r.eof()) throw std::runtime_error("TAK-X empty float32 frame");

        raw_bits_out.assign(static_cast<size_t>(channels), std::vector<uint32_t>(static_cast<size_t>(n_samples), 0u));

        uint8_t const mode = r.read_u8("TAK-X empty float32 frame");
        if (mode == 0x00u) return;
        if (mode != 0x02u) throw std::runtime_error("TAK-X unknown float32 frame mode");

        if (!r.has(5u)) throw std::runtime_error("TAK-X truncated float32 header");
        int const exp_shift = static_cast<int>(r.read_i8("TAK-X truncated float32 header"));
        if (exp_shift < -64 || exp_shift > 64) throw std::runtime_error("TAK-X invalid float32 exponent shift");
        uint32_t const int_len = r.read_u32_le("TAK-X truncated float32 header");
        auto int_span = r.read_span(static_cast<size_t>(int_len), "TAK-X truncated float32 integer layer");

        std::vector<std::vector<int64_t>> q_planar;
        decode_int_frame(int_span, channels, n_samples, q_planar);

        double const inv_scale = std::ldexp(1.0, -exp_shift);
        int const implied_ref_exp = 127 + (23 - exp_shift);
        std::vector<int64_t> hi_buf(static_cast<size_t>(n_samples));

        for (int ch = 0; ch < channels; ++ch) {
            uint8_t const mant_tz = r.read_u8("TAK-X truncated float32 mant_tz");
            auto &dst = raw_bits_out[static_cast<size_t>(ch)];
            const auto &qv = q_planar[static_cast<size_t>(ch)];

            if (mant_tz == 24u) {
                for (int i = 0; i < n_samples; ++i) {
                    float const f_recon =
                        static_cast<float>(static_cast<double>(qv[static_cast<size_t>(i)]) * inv_scale);
                    dst[static_cast<size_t>(i)] = std::bit_cast<uint32_t>(f_recon);
                }
                continue;
            }
            if (mant_tz > 24u) throw std::runtime_error("TAK-X invalid float32 mant_tz");

            uint32_t const tail_len = r.read_u32_le("TAK-X truncated float32 tail len");
            auto tail_span = r.read_span(static_cast<size_t>(tail_len), "TAK-X truncated float32 tail body");
            rans::FastBitReader tbr(tail_span);

            uint32_t const hi_len = r.read_u32_le("TAK-X truncated float32 hi len");
            auto hi_span = r.read_span(static_cast<size_t>(hi_len), "TAK-X truncated float32 hi body");
            rans::decode_residuals(hi_span, hi_buf.data(), n_samples);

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
                uint32_t const d_sh =
                    (static_cast<uint32_t>(static_cast<int32_t>(hi_buf[static_cast<size_t>(i)])) << ki) | lo;
                dst[static_cast<size_t>(i)] = rbits + (d_sh << mant_tz);
            }
        }
    }

    // =========================================================================
    // Bit-Exact 64-Bit IEEE-754 Double Codec (Exponent-Conditioned Mantissa Tail)
    // =========================================================================
    std::vector<uint8_t> encode_float64_frame(const std::vector<std::vector<uint64_t>> &raw_bits, int n_samples,
                                              const TakxConfig &cfg, FrameStats *stats_out) {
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
            uint8_t mant_tz = 53u; // 53u = exact zero error.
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
            tbw.reserve_bytes(static_cast<size_t>(n_samples) * size_t{4});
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

        rans::PlanWorkSlot flt_plan_slot{};
        if (stats_out != nullptr) {
            flt_plan_slot = {&stats_out->enc_work.rans_plan_calls, &stats_out->enc_work.rans_plan_ops};
        }
        rans::ScopedPlanWork const flt_plan_guard(stats_out != nullptr ? &flt_plan_slot : nullptr);
        for (int ch = 0; ch < channels; ++ch) {
            const auto &lay = layers[static_cast<size_t>(ch)];
            out.push_back(lay.mant_tz);
            if (lay.mant_tz >= 53u) continue;
            rans::push_u32_le(out, static_cast<uint32_t>(lay.tail_bits.size()));
            out.insert(out.end(), lay.tail_bits.begin(), lay.tail_bits.end());
            auto hi_bytes = rans::encode_residuals(lay.hi_res.data(), n_samples, cfg.preset, nullptr,
                                                   stats_out ? &stats_out->enc_work.rans_candidates : nullptr,
                                                   stats_out ? &stats_out->enc_work.rans_eval_samples : nullptr);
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
        ByteReader r(payload);
        if (r.eof()) throw std::runtime_error("TAK-X empty float64 frame");

        raw_bits_out.assign(static_cast<size_t>(channels), std::vector<uint64_t>(static_cast<size_t>(n_samples), 0ULL));

        uint8_t const mode = r.read_u8("TAK-X empty float64 frame");
        if (mode == 0x00u) return;
        if (mode != 0x01u) throw std::runtime_error("TAK-X unknown float64 frame mode");

        if (!r.has(5u)) throw std::runtime_error("TAK-X truncated float64 header");
        int const exp_shift = static_cast<int>(r.read_i8("TAK-X truncated float64 header"));
        if (exp_shift < -80 || exp_shift > 80) throw std::runtime_error("TAK-X invalid float64 exponent shift");
        uint32_t const int_len = r.read_u32_le("TAK-X truncated float64 header");
        auto int_span = r.read_span(static_cast<size_t>(int_len), "TAK-X truncated float64 integer layer");

        std::vector<std::vector<int64_t>> q_planar;
        decode_int_frame(int_span, channels, n_samples, q_planar);

        double const inv_scale = std::ldexp(1.0, -exp_shift);
        int const implied_ref_exp = 1023 + (27 - exp_shift);
        std::vector<int64_t> hi_buf(static_cast<size_t>(n_samples));

        for (int ch = 0; ch < channels; ++ch) {
            uint8_t const mant_tz = r.read_u8("TAK-X truncated float64 mant_tz");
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

            uint32_t const tail_len = r.read_u32_le("TAK-X truncated float64 tail len");
            auto tail_span = r.read_span(static_cast<size_t>(tail_len), "TAK-X truncated float64 tail body");
            rans::FastBitReader tbr(tail_span);

            uint32_t const hi_len = r.read_u32_le("TAK-X truncated float64 hi len");
            auto hi_span = r.read_span(static_cast<size_t>(hi_len), "TAK-X truncated float64 hi body");
            rans::decode_residuals(hi_span, hi_buf.data(), n_samples);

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
