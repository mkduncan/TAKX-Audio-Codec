// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/tak_encoder.cpp
#include "tak_decoder/constants.hpp"
#include "tak_encoder/decorrelate.hpp"
#include "tak_encoder/filter.hpp"
#include "tak_encoder/subframe.hpp"
#include "tak_encoder_internal.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace takenc::detail {

    // Helper: write a metadata block (type byte, 3-byte LE size, payload)
    void write_metadata_block(std::ostream &os, uint8_t tag, const uint8_t *payload, size_t payload_size) {
        if (payload_size > 0xFFFFFFu) {
            throw std::runtime_error("Metadata block exceeds 24-bit size limit");
        }
        uint8_t header[4];
        header[0] = tag;
        header[1] = static_cast<uint8_t>(payload_size & 0xFFu);
        header[2] = static_cast<uint8_t>((payload_size >> 8) & 0xFFu);
        header[3] = static_cast<uint8_t>((payload_size >> 16) & 0xFFu);
        os.write(reinterpret_cast<const char *>(header), 4);
        if (payload_size > 0 && payload != nullptr) {
            os.write(reinterpret_cast<const char *>(payload), static_cast<std::streamsize>(payload_size));
        }
    }

    // Neither this decoder nor the reference decoder can read a stream that
    // carries no audio, so such input is refused instead of being encoded.
    // With -ihs the header's size field is deliberately ignored, so the real
    // end of the input is what decides.
    bool has_no_audio_samples(const WavInfo &wav, std::istream &is, const EncoderConfig &cfg) {
        if (cfg.ignore_header_size || wav.unknown_length) return is.peek() == std::char_traits<char>::eof();
        uint32_t const src_bps = (wav.src_bps > 0) ? wav.src_bps : wav.bps;
        uint64_t const block_align = static_cast<uint64_t>(wav.channels) * static_cast<uint64_t>(src_bps / 8);
        return block_align == 0u || wav.data_size < block_align;
    }

    // Exact bijective modular two's-complement residual in bps-bit signed range:
    //   encode: err = wrap_bps_diff(orig, lossy)
    //   decode: orig = wrap_bps_add(lossy, err)
    // Guarantees zero overflow for every possible 8/16/24-bit integer pair.
    int32_t wrap_bps_diff(int32_t orig, int32_t lossy, int bps) {
        uint32_t const diff = static_cast<uint32_t>(orig) - static_cast<uint32_t>(lossy);
        if (bps == 8) {
            return static_cast<int8_t>(diff & 0xFFu);
        }
        if (bps == 16) {
            return static_cast<int16_t>(diff & 0xFFFFu);
        }
        uint32_t u24 = diff & 0xFFFFFFu;
        if ((u24 & 0x800000u) != 0u) u24 |= 0xFF000000u;
        return static_cast<int32_t>(u24);
    }

    int detect_trailing_zero_shift(const int32_t *samples, int len, int bps) {
        uint32_t mask = 0;
        for (int i = 0; i < len; i++) {
            mask |= static_cast<uint32_t>(samples[i]);
        }
        if (mask == 0u) return 0; // All-zero channel uses mode 0 directly
        int const tz = static_cast<int>(std::countr_zero(mask));
        return std::min(tz, std::min(bps - 1, 16));
    }

    void write_decorrelation_params(const Decorrelator::DecorrelationResult &d, BitStreamWriter &fw) {
        if (d.mode >= 4 && d.mode <= 5) {
            if (d.shift > 0) {
                fw.write_bit(1);
                fw.write_bits(static_cast<uint32_t>(d.shift - 1), 4);
            } else {
                fw.write_bit(0);
            }
            fw.write_bits(static_cast<uint32_t>(d.factor) & 0x3FFu, 10);
        } else if (d.mode >= 6) {
            if (d.shift > 0) {
                fw.write_bit(1);
                fw.write_bits(static_cast<uint32_t>(d.shift - 1), 4);
            } else {
                fw.write_bit(0);
            }
            fw.write_bit(d.filter_order == 16 ? 1u : 0u);
            fw.write_bit(d.dval1 ? 1u : 0u);
            fw.write_bit(d.dval2 ? 1u : 0u);
            for (int i = 0; i < d.filter_order; i += 4) {
                int const code_size = Decorrelator::filter_code_size(&d.filter[static_cast<size_t>(i)]);
                fw.write_bits(static_cast<uint32_t>(14 - code_size), 3);
                uint32_t const mask = (1u << code_size) - 1u;
                for (int j = 0; j < 4; j++) {
                    fw.write_bits(static_cast<uint32_t>(d.filter[static_cast<size_t>(i + j)]) & mask, code_size);
                }
            }
        }
    }

    void select_frame_size(int sample_rate, int bps, const EncoderConfig &cfg, int &frame_samples_out,
                           int &frame_size_type_out) {
        // Maximum 250ms frame size matches Decoder::get_nb_samples(sr, Fs250ms).
        int const max_250ms = (sample_rate * 8) >> takdecomp::constants::FRAME_DURATION_QUANT_SHIFT;

        // In optional lossy mode without an explicit -fsl#, pick an acoustically
        // agile ~90ms frame size (skipping 8-bit where shifts are minimal) so
        // per-frame sample_shift adapts to dynamics with <0.5% header overhead.
        int eff_limit = cfg.frame_size_limit;
        if (eff_limit == 0 && cfg.lossy_quality >= 0 && bps >= 16) {
            if (sample_rate <= 12000)
                eff_limit = 1024;
            else if (sample_rate <= 24000)
                eff_limit = 2048;
            else if (sample_rate <= 56000)
                eff_limit = 4096;
            else
                eff_limit = 16384; // ~170ms at 96kHz, ~85ms at 192kHz (cuts header/LPC overhead)
        }

        if (eff_limit > 0) {
            int const lim = std::min(eff_limit, std::min(16384, max_250ms));
            struct FixedOpt {
                int samples;
                takdecomp::FrameSizeType type;
            };
            constexpr FixedOpt opts[] = {
                {16384, takdecomp::FrameSizeType::Fs16384}, {8192, takdecomp::FrameSizeType::Fs8192},
                {4096, takdecomp::FrameSizeType::Fs4096},   {2048, takdecomp::FrameSizeType::Fs2048},
                {1024, takdecomp::FrameSizeType::Fs1024},   {512, takdecomp::FrameSizeType::Fs512},
            };
            for (auto const &opt : opts) {
                if (opt.samples <= lim) {
                    frame_samples_out = opt.samples;
                    frame_size_type_out = static_cast<int>(opt.type);
                    return;
                }
            }
            frame_samples_out = 512;
            frame_size_type_out = static_cast<int>(takdecomp::FrameSizeType::Fs512);
            return;
        }

        if (max_250ms <= 16384) {
            frame_samples_out = max_250ms;
            frame_size_type_out = static_cast<int>(takdecomp::FrameSizeType::Fs250ms);
        } else if (cfg.preset >= 3) {
            frame_samples_out = 16384;
            frame_size_type_out = static_cast<int>(takdecomp::FrameSizeType::Fs16384);
        } else {
            frame_samples_out = 8192;
            frame_size_type_out = static_cast<int>(takdecomp::FrameSizeType::Fs8192);
        }
    }

    std::vector<std::vector<int32_t>> unpack_pcm_frame(const std::vector<uint8_t> &raw_bytes, int n_samples,
                                                       int channels, int bps, bool is_float) {
        std::vector<std::vector<int32_t>> c(static_cast<size_t>(channels),
                                            std::vector<int32_t>(static_cast<size_t>(n_samples)));
        size_t byte_idx = 0;
        size_t const bytes_per_sample = is_float ? 4u : static_cast<size_t>(bps / 8);
        for (int i = 0; i < n_samples; i++) {
            for (int ch = 0; ch < channels; ch++) {
                if (is_float) {
                    uint32_t const bits = static_cast<uint32_t>(raw_bytes[byte_idx]) |
                                          (static_cast<uint32_t>(raw_bytes[byte_idx + 1]) << 8) |
                                          (static_cast<uint32_t>(raw_bytes[byte_idx + 2]) << 16) |
                                          (static_cast<uint32_t>(raw_bytes[byte_idx + 3]) << 24);
                    float fv = 0.0f;
                    std::memcpy(&fv, &bits, sizeof(float));
                    double const d = std::isfinite(fv) ? std::clamp(static_cast<double>(fv), -2.0, 2.0) : 0.0;
                    int64_t const q =
                        std::clamp<int64_t>(static_cast<int64_t>(std::llround(d * 8388608.0)), -8388608LL, 8388607LL);
                    c[static_cast<size_t>(ch)][static_cast<size_t>(i)] = static_cast<int32_t>(q);
                } else if (bps == 8) {
                    c[static_cast<size_t>(ch)][static_cast<size_t>(i)] =
                        static_cast<int32_t>(raw_bytes[byte_idx]) - 128;
                } else if (bps == 16) {
                    uint16_t const u16 = static_cast<uint16_t>(static_cast<uint32_t>(raw_bytes[byte_idx]) |
                                                               (static_cast<uint32_t>(raw_bytes[byte_idx + 1]) << 8));
                    c[static_cast<size_t>(ch)][static_cast<size_t>(i)] = static_cast<int16_t>(u16);
                } else if (bps == 24) {
                    uint32_t u24 = static_cast<uint32_t>(raw_bytes[byte_idx]) |
                                   (static_cast<uint32_t>(raw_bytes[byte_idx + 1]) << 8) |
                                   (static_cast<uint32_t>(raw_bytes[byte_idx + 2]) << 16);
                    if ((u24 & 0x800000u) != 0u) u24 |= 0xFF000000u;
                    c[static_cast<size_t>(ch)][static_cast<size_t>(i)] = static_cast<int32_t>(u24);
                }
                byte_idx += bytes_per_sample;
            }
        }
        return c;
    }

    void pack_pcm_frame(const std::vector<std::vector<int32_t>> &c, int n_samples, int channels, int bps,
                        std::vector<uint8_t> &out_bytes) {
        size_t const bytes_per_sample = static_cast<size_t>(bps / 8);
        out_bytes.resize(static_cast<size_t>(n_samples) * static_cast<size_t>(channels) * bytes_per_sample);
        size_t byte_idx = 0;
        for (int i = 0; i < n_samples; i++) {
            for (int ch = 0; ch < channels; ch++) {
                int32_t const v = c[static_cast<size_t>(ch)][static_cast<size_t>(i)];
                if (bps == 8) {
                    out_bytes[byte_idx] = static_cast<uint8_t>(v + 128);
                } else if (bps == 16) {
                    uint32_t const u = static_cast<uint32_t>(v);
                    out_bytes[byte_idx] = static_cast<uint8_t>(u & 0xFFu);
                    out_bytes[byte_idx + 1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
                } else if (bps == 24) {
                    uint32_t const u = static_cast<uint32_t>(v);
                    out_bytes[byte_idx] = static_cast<uint8_t>(u & 0xFFu);
                    out_bytes[byte_idx + 1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
                    out_bytes[byte_idx + 2] = static_cast<uint8_t>((u >> 16) & 0xFFu);
                }
                byte_idx += bytes_per_sample;
            }
        }
    }

    // Compute mean-square signal energy on samples[1..n-1] to detect
    // over-differencing (e.g. lpc_mode >= 1 on white noise doubles variance
    // and forces an infinite-order IIR inverse in the FIR stage).
    double channel_energy(const int32_t *p, int len) {
        double e = 0.0;
        for (int i = 1; i < len; i++) {
            double const v = static_cast<double>(p[i]);
            e += v * v;
        }
        return e;
    }

    void sort_ranked_pairs(std::array<std::pair<double, int>, 4> &arr, int count) noexcept {
        for (int i = 1; i < count; i++) {
            auto const key = arr[static_cast<size_t>(i)];
            int j = i - 1;
            while (j >= 0 && key.first < arr[static_cast<size_t>(j)].first) {
                arr[static_cast<size_t>(j + 1)] = arr[static_cast<size_t>(j)];
                --j;
            }
            arr[static_cast<size_t>(j + 1)] = key;
        }
    }

    // Encode a single channel trying the top promising lpc_mode values and
    // returning the smallest exact encoded BitStreamWriter.
    BitStreamWriter encode_single_channel_best(const std::vector<int32_t> &raw, int bps, int sample_shift,
                                               int sample_rate, const EncoderConfig &cfg) {
        int const n = static_cast<int>(raw.size());
        std::vector<int32_t> shifted(static_cast<size_t>(n));
        for (int i = 0; i < n; i++) shifted[static_cast<size_t>(i)] = raw[static_cast<size_t>(i)] >> sample_shift;

        int const max_m = std::clamp(cfg.max_frame_lpc_mode, 0, 3);
        std::array<std::pair<double, int>, 4> ranked{};
        std::array<std::vector<int32_t>, 4> diffed{};
        std::array<double, 4> est_by_m{};
        std::array<double, 4> energy_by_m{};
        int count = 0;
        for (int m = 0; m <= max_m; m++) {
            diffed[static_cast<size_t>(m)] = shifted;
            inverse_lpc(diffed[static_cast<size_t>(m)].data(), m, n);
            double const est = estimate_piecewise_lpc_bits(diffed[static_cast<size_t>(m)].data(), n);
            est_by_m[static_cast<size_t>(m)] = est;
            energy_by_m[static_cast<size_t>(m)] = channel_energy(diffed[static_cast<size_t>(m)].data(), n);
            ranked[static_cast<size_t>(count++)] = {est, m};
        }
        sort_ranked_pairs(ranked, count);

        auto is_over_diff = [&](int m) {
            return m >= 1 && energy_by_m[static_cast<size_t>(m)] > 1.5 * energy_by_m[0] &&
                   est_by_m[static_cast<size_t>(m)] > est_by_m[0];
        };

        int const tries = std::clamp(cfg.exact_frame_candidates, 1, count);
        std::vector<int> modes_to_try;
        modes_to_try.reserve(4);
        for (int i = 0; i < count && static_cast<int>(modes_to_try.size()) < tries; i++) {
            int const m = ranked[static_cast<size_t>(i)].second;
            if (!is_over_diff(m)) modes_to_try.push_back(m);
        }
        if (modes_to_try.empty()) modes_to_try.push_back(0);
        // Always consider lpc_mode 1 (when not over-differenced) and 0:
        // Gaussian variance estimates can miss sparse/clipped waveforms where
        // first-order differencing creates long zero runs, and fixed-point TAK
        // dshift scaling on clipped/transient audio favors lpc_mode 0/1 over 2/3.
        if (max_m >= 1) {
            bool has0 = false, has1 = false;
            for (int m : modes_to_try) {
                if (m == 0) has0 = true;
                if (m == 1) has1 = true;
            }
            if (!has1 && !is_over_diff(1)) modes_to_try.push_back(1);
            if (!has0 && (cfg.preset >= 1 || (!modes_to_try.empty() && modes_to_try[0] >= 2))) {
                modes_to_try.push_back(0);
            }
        }

        EncoderConfig screen_cfg = cfg;
        screen_cfg.fast_split_screen = true;
        screen_cfg.try_burg = false;
        screen_cfg.try_tukey = false;
        screen_cfg.refinement_passes = 0;
        screen_cfg.refinement_taps = 0;
        screen_cfg.max_compression = false;

        std::vector<int> finalists = modes_to_try;
        if (modes_to_try.size() > 1) {
            std::vector<std::pair<size_t, int>> screened;
            screened.reserve(modes_to_try.size());
            for (int m : modes_to_try) {
                BitStreamWriter bw;
                encode_channel(diffed[static_cast<size_t>(m)].data(), n, bps, sample_shift, m, sample_rate, screen_cfg,
                               bw);
                screened.push_back({bw.get_pos(), m});
            }
            std::sort(screened.begin(), screened.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
            finalists.clear();
            finalists.push_back(screened[0].second);
            int const max_m_fin = (cfg.preset == 0) ? 1 : ((cfg.preset <= 2) ? 2 : 3);
            size_t const margin_num = (cfg.preset <= 2) ? 206u : 210u;
            for (size_t fi = 1; fi < screened.size() && static_cast<int>(finalists.size()) < max_m_fin; fi++) {
                if (screened[fi].first * 200u <= screened[0].first * margin_num) {
                    finalists.push_back(screened[fi].second);
                }
            }
        }

        EncoderConfig rank_cfg = cfg;
        rank_cfg.deep_polish = false;

        if (finalists.size() == 1) {
            BitStreamWriter bw;
            encode_channel(diffed[static_cast<size_t>(finalists[0])].data(), n, bps, sample_shift, finalists[0],
                           sample_rate, cfg, bw);
            return bw;
        }

        int best_m = finalists[0];
        size_t best_rank_bits = std::numeric_limits<size_t>::max();
        BitStreamWriter best_rank_bw;
        for (int m : finalists) {
            BitStreamWriter bw;
            encode_channel(diffed[static_cast<size_t>(m)].data(), n, bps, sample_shift, m, sample_rate, rank_cfg, bw);
            if (bw.get_pos() < best_rank_bits) {
                best_rank_bits = bw.get_pos();
                best_m = m;
                best_rank_bw = std::move(bw);
            }
        }

        if (!cfg.deep_polish) {
            return best_rank_bw;
        }
        BitStreamWriter polished;
        encode_channel(diffed[static_cast<size_t>(best_m)].data(), n, bps, sample_shift, best_m, sample_rate, cfg,
                       polished);
        if (polished.get_pos() < best_rank_bits) {
            return polished;
        }
        return best_rank_bw;
    }

    // Encode a stereo frame payload (channels 0 & 1 + decorrelation header/params),
    // jointly optimizing lpc_mode, sample_shift, and decorrelation mode 0..7.
    void encode_stereo_payload(const std::vector<std::vector<int32_t>> &raw_c, int n, int bps, int sample_rate,
                               const EncoderConfig &cfg, BitStreamWriter &fw) {
        int const sh0 = detect_trailing_zero_shift(raw_c[0].data(), n, bps);
        int const sh1 = detect_trailing_zero_shift(raw_c[1].data(), n, bps);
        int const common_sh = std::min(sh0, sh1);
        int const max_m = std::clamp(cfg.max_frame_lpc_mode, 0, 3);

        struct StereoCand {
            int lpc0 = 0;
            int lpc1 = 0;
            int shift0 = 0;
            int shift1 = 0;
            Decorrelator::DecorrelationResult dec{};
            double est_cost = 0.0;
        };

        std::vector<StereoCand> cands;
        cands.reserve(16);

        // Prepared shifted channels for common_sh.
        std::vector<int32_t> base0(static_cast<size_t>(n));
        std::vector<int32_t> base1(static_cast<size_t>(n));
        for (int i = 0; i < n; i++) {
            base0[static_cast<size_t>(i)] = raw_c[0][static_cast<size_t>(i)] >> common_sh;
            base1[static_cast<size_t>(i)] = raw_c[1][static_cast<size_t>(i)] >> common_sh;
        }

        // Pre-rank shared lpc_modes 0..max_m by fast LPC estimate so we only
        // run full cross-FIR decorrelation search on the top promising modes.
        std::array<std::vector<int32_t>, 4> d0{};
        std::array<std::vector<int32_t>, 4> d1{};
        std::array<std::pair<double, int>, 4> lpc_rank{};
        std::array<double, 4> est_m{};
        std::array<double, 4> energy_m{};
        int lpc_cnt = 0;
        for (int m = 0; m <= max_m; m++) {
            d0[static_cast<size_t>(m)] = base0;
            d1[static_cast<size_t>(m)] = base1;
            inverse_lpc(d0[static_cast<size_t>(m)].data(), m, n);
            inverse_lpc(d1[static_cast<size_t>(m)].data(), m, n);
            double const e = estimate_piecewise_lpc_bits(d0[static_cast<size_t>(m)].data(), n) +
                             estimate_piecewise_lpc_bits(d1[static_cast<size_t>(m)].data(), n);
            est_m[static_cast<size_t>(m)] = e;
            energy_m[static_cast<size_t>(m)] = channel_energy(d0[static_cast<size_t>(m)].data(), n) +
                                               channel_energy(d1[static_cast<size_t>(m)].data(), n);
            lpc_rank[static_cast<size_t>(lpc_cnt++)] = {e, m};
        }
        sort_ranked_pairs(lpc_rank, lpc_cnt);

        auto is_stereo_over_diff = [&](int m) {
            return m >= 1 && energy_m[static_cast<size_t>(m)] > 1.5 * energy_m[0] &&
                   est_m[static_cast<size_t>(m)] > est_m[0];
        };

        std::vector<int> lpc_to_search;
        int const search_limit = (cfg.preset == 0) ? 1 : ((cfg.preset == 1) ? 2 : lpc_cnt);
        for (int i = 0; i < lpc_cnt && static_cast<int>(lpc_to_search.size()) < search_limit; i++) {
            int const m = lpc_rank[static_cast<size_t>(i)].second;
            if (!is_stereo_over_diff(m)) lpc_to_search.push_back(m);
        }
        if (lpc_to_search.empty()) lpc_to_search.push_back(0);
        // Always ensure lpc_mode = 1 (when not over-differenced) is searched on -p1+.
        if (cfg.preset >= 1 && max_m >= 1 && !is_stereo_over_diff(1) &&
            std::find(lpc_to_search.begin(), lpc_to_search.end(), 1) == lpc_to_search.end()) {
            lpc_to_search.push_back(1);
        }

        std::vector<StereoCand> per_lpc_best;
        std::vector<StereoCand> family_best_simple; // modes 0..3
        std::vector<StereoCand> family_best_scaled; // modes 4..5
        std::vector<StereoCand> family_best_fir;    // modes 6..7
        for (int m : lpc_to_search) {
            auto decs = Decorrelator::find_best_candidates(d0[static_cast<size_t>(m)].data(),
                                                           d1[static_cast<size_t>(m)].data(), n, 8);
            bool got_simple = false, got_scaled = false, got_fir = false;
            for (size_t k = 0; k < decs.size(); k++) {
                StereoCand sc;
                sc.lpc0 = m;
                sc.lpc1 = m;
                sc.shift0 = common_sh;
                sc.shift1 = common_sh;
                sc.est_cost = decs[k].est_cost;
                sc.dec = std::move(decs[k]);
                if (k == 0) per_lpc_best.push_back(sc);
                if (sc.dec.mode <= 3 && !got_simple) {
                    family_best_simple.push_back(sc);
                    got_simple = true;
                }
                if ((sc.dec.mode == 4 || sc.dec.mode == 5) && !got_scaled) {
                    family_best_scaled.push_back(sc);
                    got_scaled = true;
                }
                if (sc.dec.mode >= 6 && !got_fir) {
                    family_best_fir.push_back(sc);
                    got_fir = true;
                }
                if (k < 4) cands.push_back(std::move(sc));
            }
        }

        auto cmp_est = [](const StereoCand &a, const StereoCand &b) { return a.est_cost < b.est_cost; };
        std::sort(cands.begin(), cands.end(), cmp_est);
        std::sort(family_best_simple.begin(), family_best_simple.end(), cmp_est);
        std::sort(family_best_scaled.begin(), family_best_scaled.end(), cmp_est);
        std::sort(family_best_fir.begin(), family_best_fir.end(), cmp_est);

        int const max_exact = std::max(1, cfg.exact_frame_candidates);
        std::vector<StereoCand> chosen;
        chosen.reserve(static_cast<size_t>(max_exact + 4));
        auto already_in = [](const std::vector<StereoCand> &list, const StereoCand &s) {
            for (const auto &x : list) {
                if (x.lpc0 == s.lpc0 && x.lpc1 == s.lpc1 && x.shift0 == s.shift0 && x.shift1 == s.shift1 &&
                    x.dec.mode == s.dec.mode) {
                    return true;
                }
            }
            return false;
        };

        for (const auto &c : cands) {
            if (static_cast<int>(chosen.size()) >= max_exact) break;
            if (!already_in(chosen, c)) chosen.push_back(c);
        }
        // Guarantee mode-family diversity ({0..3}, {4..5}, {6..7}) and lpc_mode=1
        // so a winning scaled or simple mode is never dropped by a cross-FIR estimate.
        if (cfg.preset >= 1) {
            if (!family_best_simple.empty() && !already_in(chosen, family_best_simple[0])) {
                chosen.push_back(family_best_simple[0]);
            }
            if (!family_best_scaled.empty() && !already_in(chosen, family_best_scaled[0])) {
                chosen.push_back(family_best_scaled[0]);
            }
            if (!family_best_fir.empty() && !already_in(chosen, family_best_fir[0])) {
                chosen.push_back(family_best_fir[0]);
            }
            if (max_m >= 1) {
                for (const auto &b : per_lpc_best) {
                    if (b.lpc0 == 1 && !already_in(chosen, b)) {
                        chosen.push_back(b);
                        break;
                    }
                }
                // Also include the best lpc_mode=1 scaled mode (4/5) at -p2+!
                if (cfg.preset >= 2) {
                    for (const auto &b : family_best_scaled) {
                        if (b.lpc0 == 1 && !already_in(chosen, b)) {
                            chosen.push_back(b);
                            break;
                        }
                    }
                }
            }
        }

        // If channels have different trailing zero shifts (or at -p3+ when independent
        // per-channel lpc_modes may beat shared lpc_mode), also consider mode 0
        // with independent per-channel (sample_shift, lpc_mode).
        bool const diff_shifts = (sh0 != sh1);
        bool const try_indep_mode0 =
            diff_shifts || (cfg.preset >= 3 && !family_best_simple.empty() && family_best_simple[0].dec.mode == 0);

        std::vector<int32_t> enc0(static_cast<size_t>(n));
        std::vector<int32_t> enc1(static_cast<size_t>(n));

        // Two-stage stereo selection: screen all chosen (lpc_mode, decorr)
        // candidates cheaply, then run full multi-split + multi-estimator +
        // refinement on the top finalists.
        std::vector<size_t> finalist_indices;
        if (chosen.size() > 1 && cfg.preset >= 1) {
            EncoderConfig screen_cfg = cfg;
            screen_cfg.fast_split_screen = true;
            screen_cfg.try_burg = false;
            screen_cfg.try_tukey = false;
            screen_cfg.refinement_passes = 0;
            screen_cfg.refinement_taps = 0;
            screen_cfg.max_compression = false;

            std::vector<std::pair<size_t, size_t>> scores;
            scores.reserve(chosen.size());
            for (size_t ci = 0; ci < chosen.size(); ci++) {
                const auto &sc = chosen[ci];
                Decorrelator::apply_result(sc.dec, d0[static_cast<size_t>(sc.lpc0)].data(),
                                           d1[static_cast<size_t>(sc.lpc1)].data(), enc0.data(), enc1.data(), n);
                BitStreamWriter trial;
                encode_channel(enc0.data(), n, bps, sc.shift0, sc.lpc0, sample_rate, screen_cfg, trial);
                encode_channel(enc1.data(), n, bps, sc.shift1, sc.lpc1, sample_rate, screen_cfg, trial);
                trial.write_bit(0);
                trial.write_bits(static_cast<uint32_t>(sc.dec.mode), 3);
                write_decorrelation_params(sc.dec, trial);
                scores.push_back({trial.get_pos(), ci});
            }
            std::sort(scores.begin(), scores.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
            int const max_fin = (cfg.preset <= 1) ? 2 : ((cfg.preset == 2) ? 3 : ((cfg.preset == 3) ? 4 : 6));
            size_t const margin_num = (cfg.preset <= 2) ? 205u : ((cfg.preset == 3) ? 208u : 212u);
            finalist_indices.push_back(scores[0].second);
            for (size_t fi = 1; fi < scores.size() && static_cast<int>(finalist_indices.size()) < max_fin; fi++) {
                if (scores[fi].first * 200u <= scores[0].first * margin_num) {
                    finalist_indices.push_back(scores[fi].second);
                }
            }
        } else {
            for (size_t ci = 0; ci < chosen.size(); ci++) finalist_indices.push_back(ci);
        }

        EncoderConfig rank_cfg = cfg;
        rank_cfg.deep_polish = false;

        BitStreamWriter best_payload;
        size_t best_bits = std::numeric_limits<size_t>::max();
        size_t best_ci = finalist_indices[0];

        // Rank finalists with full split discovery (deep_polish=false), then run
        // cut-sliding + all 7 deep estimators + tap/RD polish ONLY on the winner.
        if (finalist_indices.size() == 1) {
            const auto &sc = chosen[finalist_indices[0]];
            Decorrelator::apply_result(sc.dec, d0[static_cast<size_t>(sc.lpc0)].data(),
                                       d1[static_cast<size_t>(sc.lpc1)].data(), enc0.data(), enc1.data(), n);
            encode_channel(enc0.data(), n, bps, sc.shift0, sc.lpc0, sample_rate, cfg, best_payload);
            encode_channel(enc1.data(), n, bps, sc.shift1, sc.lpc1, sample_rate, cfg, best_payload);
            best_payload.write_bit(0);
            best_payload.write_bits(static_cast<uint32_t>(sc.dec.mode), 3);
            write_decorrelation_params(sc.dec, best_payload);
            best_bits = best_payload.get_pos();
        } else {
            for (size_t ci : finalist_indices) {
                const auto &sc = chosen[ci];
                Decorrelator::apply_result(sc.dec, d0[static_cast<size_t>(sc.lpc0)].data(),
                                           d1[static_cast<size_t>(sc.lpc1)].data(), enc0.data(), enc1.data(), n);
                BitStreamWriter trial;
                encode_channel(enc0.data(), n, bps, sc.shift0, sc.lpc0, sample_rate, rank_cfg, trial);
                encode_channel(enc1.data(), n, bps, sc.shift1, sc.lpc1, sample_rate, rank_cfg, trial);
                trial.write_bit(0); // single stereo decorrelation segment (FFmpeg + Takc compatible)
                trial.write_bits(static_cast<uint32_t>(sc.dec.mode), 3);
                write_decorrelation_params(sc.dec, trial);

                if (trial.get_pos() < best_bits) {
                    best_bits = trial.get_pos();
                    best_ci = ci;
                    best_payload = std::move(trial);
                }
            }
            if (cfg.deep_polish) {
                const auto &sc = chosen[best_ci];
                Decorrelator::apply_result(sc.dec, d0[static_cast<size_t>(sc.lpc0)].data(),
                                           d1[static_cast<size_t>(sc.lpc1)].data(), enc0.data(), enc1.data(), n);
                BitStreamWriter polished;
                encode_channel(enc0.data(), n, bps, sc.shift0, sc.lpc0, sample_rate, cfg, polished);
                encode_channel(enc1.data(), n, bps, sc.shift1, sc.lpc1, sample_rate, cfg, polished);
                polished.write_bit(0);
                polished.write_bits(static_cast<uint32_t>(sc.dec.mode), 3);
                write_decorrelation_params(sc.dec, polished);
                if (polished.get_pos() < best_bits) {
                    best_bits = polished.get_pos();
                    best_payload = std::move(polished);
                }
            }
        }

        // Native TAK 2-part stereo decorrelation splitting (nb_subframes_ = 2):
        // Detects mid-frame stereo panning / correlation / chord transitions in O(n)
        // using prefix sums over subframe_scale blocks, and lets each half use its own
        // optimal decorrelation mode / dfactor / cross-FIR filter (7-bit header overhead).
        if (cfg.preset >= 2) {
            int const base_align = (((sample_rate + 511) >> 9) + 3) & ~3;
            int const subframe_scale = base_align << 1;
            int const sub_n = n - 1;
            int const max_cut_unit =
                (sub_n >= 2 * subframe_scale) ? std::min(63, (sub_n - subframe_scale) / subframe_scale) : 0;
            if (max_cut_unit >= 1) {
                int const m = chosen[best_ci].lpc0;
                const int32_t *s0 = d0[static_cast<size_t>(m)].data();
                const int32_t *s1 = d1[static_cast<size_t>(m)].data();
                int const B = max_cut_unit + 1;

                std::vector<double> p00(static_cast<size_t>(B + 1), 0.0);
                std::vector<double> p11(static_cast<size_t>(B + 1), 0.0);
                std::vector<double> p01(static_cast<size_t>(B + 1), 0.0);
                auto b_off = [&](int b) { return (b >= B) ? n : (1 + b * subframe_scale); };
                for (int b = 0; b < B; b++) {
                    int const i0 = b_off(b);
                    int const i1 = b_off(b + 1);
                    double e00 = 0.0, e11 = 0.0, e01 = 0.0;
                    for (int i = i0; i < i1; i++) {
                        double const a = static_cast<double>(s0[i]);
                        double const c = static_cast<double>(s1[i]);
                        e00 += a * a;
                        e11 += c * c;
                        e01 += a * c;
                    }
                    p00[static_cast<size_t>(b + 1)] = p00[static_cast<size_t>(b)] + e00;
                    p11[static_cast<size_t>(b + 1)] = p11[static_cast<size_t>(b)] + e11;
                    p01[static_cast<size_t>(b + 1)] = p01[static_cast<size_t>(b)] + e01;
                }

                // Volume-invariant stereo correlation change-point detector:
                // Measures ONLY the bit savings from letting each half choose its own
                // optimal inter-channel regression factor vs. a single whole-frame
                // factor (eliminating Jensen's-inequality false triggers from pure
                // amplitude / loudness changes that channel subframe splitting already handles).
                double const E00 = std::max(1.0, p00[static_cast<size_t>(B)]);
                double const E11 = std::max(1.0, p11[static_cast<size_t>(B)]);
                double const E01 = p01[static_cast<size_t>(B)];
                double const beta1_whole = E01 / E00;
                double const beta0_whole = E01 / E11;

                auto span_stereo_gain = [&](int a, int b, bool dir01) -> double {
                    int const len = b_off(b) - b_off(a);
                    if (len <= 0) return 0.0;
                    double const e00 = std::max(1.0, p00[static_cast<size_t>(b)] - p00[static_cast<size_t>(a)]);
                    double const e11 = std::max(1.0, p11[static_cast<size_t>(b)] - p11[static_cast<size_t>(a)]);
                    double const e01 = p01[static_cast<size_t>(b)] - p01[static_cast<size_t>(a)];
                    if (dir01) {
                        double const err_w =
                            std::max(1.0, e11 - 2.0 * beta1_whole * e01 + beta1_whole * beta1_whole * e00);
                        double const err_s = std::max(1.0, e11 - (e01 * e01) / e00);
                        return (err_w > err_s) ? (0.5 * static_cast<double>(len) * std::log2(err_w / err_s)) : 0.0;
                    } else {
                        double const err_w =
                            std::max(1.0, e00 - 2.0 * beta0_whole * e01 + beta0_whole * beta0_whole * e11);
                        double const err_s = std::max(1.0, e00 - (e01 * e01) / e11);
                        return (err_w > err_s) ? (0.5 * static_cast<double>(len) * std::log2(err_w / err_s)) : 0.0;
                    }
                };

                double best_gain = 0.0;
                int best_s = -1;
                for (int s = 1; s < B; s++) {
                    double const g1 = span_stereo_gain(0, s, true) + span_stereo_gain(s, B, true);
                    double const g0 = span_stereo_gain(0, s, false) + span_stereo_gain(s, B, false);
                    double const g = std::min(g1, g0);
                    if (g > best_gain) {
                        best_gain = g;
                        best_s = s;
                    }
                }

                // Gather candidate split points:
                // 1) Volume-invariant scalar stereo correlation change-point (catches pan switches)
                // 2) Structural mid/third splits when cross-FIR or scaled decorrelation won
                //    (catches chord/delay/spectral stereo transitions where 0-lag r^2 is unchanged).
                // Pre-screen all candidates cheaply via Decorrelator::find_best_candidates (< 1ms),
                // then run full encode_channel ONLY on the single best candidate if it improves est_cost.
                double const min_gain = (cfg.preset >= 4) ? 64.0 : ((cfg.preset == 3) ? 96.0 : 128.0);
                std::vector<int> split_cands;
                auto add_cand = [&](int s) {
                    if (s >= 1 && s <= max_cut_unit &&
                        std::find(split_cands.begin(), split_cands.end(), s) == split_cands.end()) {
                        split_cands.push_back(s);
                    }
                };
                if (best_s >= 1 && best_gain > 32.0) add_cand(best_s);
                if (chosen[best_ci].dec.mode >= 4) add_cand(B / 2);
                if (cfg.preset >= 4 && chosen[best_ci].dec.mode >= 6) {
                    add_cand(B / 3);
                    add_cand((2 * B) / 3);
                }

                int best_split_idx = -1;
                double best_split_est = std::numeric_limits<double>::infinity();
                Decorrelator::DecorrelationResult best_dec1{};
                Decorrelator::DecorrelationResult best_dec2{};

                for (int split_idx : split_cands) {
                    int const len1 = split_idx * subframe_scale;
                    int const len2 = sub_n - len1;
                    if (len1 < subframe_scale || len2 < subframe_scale) continue;

                    auto decs1 = Decorrelator::find_best_candidates(s0, s1, len1 + 1, 1);
                    auto decs2 = Decorrelator::find_best_candidates(s0 + len1, s1 + len1, len2 + 1, 1);
                    if (decs1.empty() || decs2.empty()) continue;
                    if (decs1[0].mode == decs2[0].mode && decs1[0].mode <= 3) continue;

                    double const est = decs1[0].est_cost + decs2[0].est_cost + 32.0;
                    if (est < best_split_est) {
                        best_split_est = est;
                        best_split_idx = split_idx;
                        best_dec1 = std::move(decs1[0]);
                        best_dec2 = std::move(decs2[0]);
                    }
                }

                bool const halves_differ = (best_dec1.mode != best_dec2.mode) || (best_dec1.shift != best_dec2.shift) ||
                                           (best_dec1.factor != best_dec2.factor) ||
                                           (best_dec1.filter != best_dec2.filter);
                double const est_tol = (cfg.preset >= 4) ? 1.020 : ((cfg.preset == 3) ? 1.015 : 1.010);
                if (best_split_idx >= 1 && halves_differ &&
                    (best_split_est < chosen[best_ci].est_cost * est_tol || best_gain > min_gain)) {
                    int const len1 = best_split_idx * subframe_scale;
                    int const len2 = sub_n - len1;
                    Decorrelator::apply_result(best_dec1, s0, s1, enc0.data(), enc1.data(), len1 + 1);
                    std::vector<int32_t> tmp0(static_cast<size_t>(len2 + 1));
                    std::vector<int32_t> tmp1(static_cast<size_t>(len2 + 1));
                    Decorrelator::apply_result(best_dec2, s0 + len1, s1 + len1, tmp0.data(), tmp1.data(), len2 + 1);
                    std::copy(tmp0.begin() + 1, tmp0.end(), enc0.begin() + 1 + len1);
                    std::copy(tmp1.begin() + 1, tmp1.end(), enc1.begin() + 1 + len1);

                    auto encode_split_stereo = [&](const EncoderConfig &ecfg) {
                        BitStreamWriter bw;
                        encode_channel(enc0.data(), n, bps, common_sh, m, sample_rate, ecfg, bw);
                        encode_channel(enc1.data(), n, bps, common_sh, m, sample_rate, ecfg, bw);
                        bw.write_bit(1); // nb_subframes = 2
                        bw.write_bits(static_cast<uint32_t>(best_split_idx), 6);
                        bw.write_bits(static_cast<uint32_t>(best_dec1.mode), 3);
                        write_decorrelation_params(best_dec1, bw);
                        bw.write_bits(static_cast<uint32_t>(best_dec2.mode), 3);
                        write_decorrelation_params(best_dec2, bw);
                        return bw;
                    };

                    BitStreamWriter split_bw = encode_split_stereo(rank_cfg);
                    if (cfg.deep_polish && split_bw.get_pos() * 200u <= best_bits * 201u) {
                        BitStreamWriter split_pol = encode_split_stereo(cfg);
                        if (split_pol.get_pos() < split_bw.get_pos()) {
                            split_bw = std::move(split_pol);
                        }
                    }
                    if (split_bw.get_pos() < best_bits) {
                        best_bits = split_bw.get_pos();
                        best_payload = std::move(split_bw);
                    }
                }
            }
        }

        if (try_indep_mode0) {
            BitStreamWriter bw0 = encode_single_channel_best(raw_c[0], bps, sh0, sample_rate, cfg);
            BitStreamWriter bw1 = encode_single_channel_best(raw_c[1], bps, sh1, sample_rate, cfg);
            // Re-encode only if estimated better, or write into a trial writer.
            size_t const est_indep = bw0.get_pos() + bw1.get_pos() + 4;
            if (est_indep < best_bits) {
                // Copy bit-exact via helper lambda? Instead re-run on the winning independent modes
                // directly into a clean BitStreamWriter if needed — even simpler: copy bits.
                BitStreamWriter trial;
                auto append_bw = [&](const BitStreamWriter &src) {
                    size_t const total = src.get_pos();
                    size_t const full_bytes = total / 8;
                    int const rem_bits = static_cast<int>(total % 8);
                    const auto &bytes = src.get_data();
                    for (size_t bi = 0; bi < full_bytes; bi++) {
                        trial.write_bits(bytes[bi], 8);
                    }
                    if (rem_bits > 0) {
                        // Need remaining bits from src: flush a copy to read them cleanly.
                        BitStreamWriter copy = src;
                        copy.align_write_bits();
                        trial.write_bits(copy.get_data()[full_bytes], rem_bits);
                    }
                };
                append_bw(bw0);
                append_bw(bw1);
                trial.write_bit(0);
                trial.write_bits(0, 3); // mode 0
                if (trial.get_pos() < best_bits) {
                    best_bits = trial.get_pos();
                    best_payload = std::move(trial);
                }
            }
        }

        // Copy best_payload bit-for-bit into fw.
        size_t const total = best_payload.get_pos();
        size_t const full_bytes = total / 8;
        int const rem_bits = static_cast<int>(total % 8);
        BitStreamWriter aligned = std::move(best_payload);
        aligned.align_write_bits();
        const auto &bytes = aligned.get_data();
        for (size_t bi = 0; bi < full_bytes; bi++) {
            fw.write_bits(bytes[bi], 8);
        }
        if (rem_bits > 0) {
            fw.write_bits(bytes[full_bytes], rem_bits);
        }
    }

    // Encode a multichannel (>2 channels) frame payload, optionally using TAK's
    // native multichannel decorrelation forest (MC_DMODES = {1, 3, 4, 6}).
    void encode_multichannel_payload(const std::vector<std::vector<int32_t>> &raw_c, int channels, int n, int bps,
                                     int sample_rate, const EncoderConfig &cfg, BitStreamWriter &fw) {
        auto append_bw = [](BitStreamWriter &dst, const BitStreamWriter &src) {
            size_t const total = src.get_pos();
            size_t const full_bytes = total / 8;
            int const rem_bits = static_cast<int>(total % 8);
            BitStreamWriter copy = src;
            copy.align_write_bits();
            const auto &bytes = copy.get_data();
            for (size_t bi = 0; bi < full_bytes; bi++) {
                dst.write_bits(bytes[bi], 8);
            }
            if (rem_bits > 0) {
                dst.write_bits(bytes[full_bytes], rem_bits);
            }
        };

        // Deduplicate byte-identical channels so independent encoding never repeats
        // work on identical multichannel tracks (e.g. dual-mono or multi-channel test signals).
        std::vector<int> shifts(static_cast<size_t>(channels), 0);
        std::vector<int> dup_of(static_cast<size_t>(channels), -1);
        for (int ch = 0; ch < channels; ch++) {
            shifts[static_cast<size_t>(ch)] = detect_trailing_zero_shift(raw_c[static_cast<size_t>(ch)].data(), n, bps);
            for (int prev = 0; prev < ch; prev++) {
                if (raw_c[static_cast<size_t>(ch)] == raw_c[static_cast<size_t>(prev)]) {
                    dup_of[static_cast<size_t>(ch)] = prev;
                    break;
                }
            }
        }

        struct MCEntry {
            int chan1 = 0;
            bool present = false;
            int index = 0;
            int chan2 = 0;
            Decorrelator::DecorrelationResult res{};
        };

        struct MCForestPlan {
            int lpc_mode = 0;
            uint32_t used_as_ref = 0;
            std::vector<MCEntry> entries;
        };

        // Step 1: Discover candidate MC decorrelation forests first (cheap LPC/correlation
        // scan) so uncorrelated frames skip Stage-1 ranking and encode each channel once.
        int common_sh = shifts[0];
        for (int ch = 1; ch < channels; ch++) common_sh = std::min(common_sh, shifts[static_cast<size_t>(ch)]);

        std::vector<MCForestPlan> mc_plans;
        if (cfg.try_mc_decorr && channels <= takdecomp::constants::MAX_CHANNELS) {
            int const max_m = std::clamp(cfg.max_frame_lpc_mode, 0, 3);
            std::array<std::pair<double, int>, 4> mc_lpc_rank{};
            std::array<double, 4> mc_est_m{};
            std::array<double, 4> mc_energy_m{};
            int mc_lpc_cnt = 0;
            std::vector<std::vector<int32_t>> work_c(static_cast<size_t>(channels),
                                                     std::vector<int32_t>(static_cast<size_t>(n)));
            std::array<std::vector<double>, 4> mc_base_est{};
            for (int m = 0; m <= max_m; m++) {
                mc_base_est[static_cast<size_t>(m)].resize(static_cast<size_t>(channels), 0.0);
                double sum_est = 0.0;
                double sum_en = 0.0;
                for (int ch = 0; ch < channels; ch++) {
                    if (dup_of[static_cast<size_t>(ch)] >= 0) {
                        int const p = dup_of[static_cast<size_t>(ch)];
                        double const e = mc_base_est[static_cast<size_t>(m)][static_cast<size_t>(p)];
                        mc_base_est[static_cast<size_t>(m)][static_cast<size_t>(ch)] = e;
                        sum_est += e;
                        sum_en += channel_energy(work_c[static_cast<size_t>(p)].data(), n);
                        continue;
                    }
                    for (int i = 0; i < n; i++) {
                        work_c[static_cast<size_t>(ch)][static_cast<size_t>(i)] =
                            raw_c[static_cast<size_t>(ch)][static_cast<size_t>(i)] >> common_sh;
                    }
                    inverse_lpc(work_c[static_cast<size_t>(ch)].data(), m, n);
                    double const e = estimate_piecewise_lpc_bits(work_c[static_cast<size_t>(ch)].data(), n);
                    mc_base_est[static_cast<size_t>(m)][static_cast<size_t>(ch)] = e;
                    sum_est += e;
                    sum_en += channel_energy(work_c[static_cast<size_t>(ch)].data(), n);
                }
                mc_est_m[static_cast<size_t>(m)] = sum_est;
                mc_energy_m[static_cast<size_t>(m)] = sum_en;
                mc_lpc_rank[static_cast<size_t>(mc_lpc_cnt++)] = {sum_est, m};
            }
            sort_ranked_pairs(mc_lpc_rank, mc_lpc_cnt);

            auto is_mc_over_diff = [&](int m) {
                return m >= 1 && mc_energy_m[static_cast<size_t>(m)] > 1.5 * mc_energy_m[0] &&
                       mc_est_m[static_cast<size_t>(m)] > mc_est_m[0];
            };

            std::vector<int> mc_lpcs;
            int const mc_lpc_tries =
                (cfg.preset <= 1) ? 1 : ((cfg.preset <= 3) ? 2 : (cfg.max_compression ? mc_lpc_cnt : 2));
            for (int i = 0; i < mc_lpc_cnt && static_cast<int>(mc_lpcs.size()) < mc_lpc_tries; i++) {
                int const m = mc_lpc_rank[static_cast<size_t>(i)].second;
                if (!is_mc_over_diff(m)) mc_lpcs.push_back(m);
            }
            if (mc_lpcs.empty()) mc_lpcs.push_back(0);
            if (cfg.preset >= 2 && max_m >= 1 && !is_mc_over_diff(1) &&
                std::find(mc_lpcs.begin(), mc_lpcs.end(), 1) == mc_lpcs.end()) {
                mc_lpcs.push_back(1);
            }

            for (int best_mc_lpc : mc_lpcs) {
                for (int ch = 0; ch < channels; ch++) {
                    for (int i = 0; i < n; i++) {
                        work_c[static_cast<size_t>(ch)][static_cast<size_t>(i)] =
                            raw_c[static_cast<size_t>(ch)][static_cast<size_t>(i)] >> common_sh;
                    }
                    inverse_lpc(work_c[static_cast<size_t>(ch)].data(), best_mc_lpc, n);
                }
                const auto &base_est = mc_base_est[static_cast<size_t>(best_mc_lpc)];

                struct Edge {
                    int c2;
                    int c1;
                    int index;
                    Decorrelator::DecorrelationResult res;
                    double gain;
                };
                std::vector<Edge> edges;
                for (int c2 = 0; c2 < channels; c2++) {
                    for (int c1 = 0; c1 < channels; c1++) {
                        if (c1 == c2) continue;
                        bool const identical = (work_c[static_cast<size_t>(c2)] == work_c[static_cast<size_t>(c1)]);
                        double const b2 = base_est[static_cast<size_t>(c2)];
                        double const b1 = base_est[static_cast<size_t>(c1)];

                        if (identical) {
                            Decorrelator::DecorrelationResult r;
                            double g = 0.0;
                            if (Decorrelator::evaluate_mc_pair(1, work_c[static_cast<size_t>(c2)].data(),
                                                               work_c[static_cast<size_t>(c1)].data(), n, r, g, b2,
                                                               b1) &&
                                g > 128.0) {
                                edges.push_back({c2, c1, 0, std::move(r), g});
                            }
                            continue;
                        }

                        if (c2 < c1) {
                            Decorrelator::DecorrelationResult r;
                            double g = 0.0;
                            if (Decorrelator::evaluate_mc_pair(3, work_c[static_cast<size_t>(c2)].data(),
                                                               work_c[static_cast<size_t>(c1)].data(), n, r, g, b2,
                                                               b1) &&
                                g > 128.0) {
                                edges.push_back({c2, c1, 1, std::move(r), g});
                            }
                        }
                        for (int idx : {0, 2, 3}) {
                            int const mode = takdecomp::constants::MC_DMODES[static_cast<size_t>(idx)];
                            Decorrelator::DecorrelationResult r;
                            double g = 0.0;
                            if (Decorrelator::evaluate_mc_pair(mode, work_c[static_cast<size_t>(c2)].data(),
                                                               work_c[static_cast<size_t>(c1)].data(), n, r, g, b2,
                                                               b1) &&
                                g > 128.0) {
                                edges.push_back({c2, c1, idx, std::move(r), g});
                            }
                        }
                    }
                }

                if (edges.empty()) continue;

                std::sort(edges.begin(), edges.end(), [](const Edge &a, const Edge &b) { return a.gain > b.gain; });

                std::vector<MCEntry> entries;
                uint32_t covered = 0;
                uint32_t const full_mask = (1u << channels) - 1u;

                while (covered != full_mask) {
                    bool added = false;
                    for (const auto &e : edges) {
                        bool const c1_cov = (covered & (1u << e.c1)) != 0u;
                        bool const c2_cov = (covered & (1u << e.c2)) != 0u;
                        if (e.index == 1) {
                            if (!c1_cov && !c2_cov) {
                                entries.push_back({e.c1, true, 1, e.c2, e.res});
                                covered |= (1u << e.c1) | (1u << e.c2);
                                added = true;
                                break;
                            }
                        } else {
                            if (!c1_cov && c2_cov) {
                                entries.push_back({e.c1, true, e.index, e.c2, e.res});
                                covered |= (1u << e.c1);
                                added = true;
                                break;
                            }
                        }
                    }
                    if (added) continue;

                    int root = -1;
                    for (const auto &e : edges) {
                        if (e.index != 1 && ((covered & (1u << e.c2)) == 0u) && ((covered & (1u << e.c1)) == 0u)) {
                            root = e.c2;
                            break;
                        }
                    }
                    if (root < 0) {
                        for (int ch = 0; ch < channels; ch++) {
                            if ((covered & (1u << ch)) == 0u) {
                                root = ch;
                                break;
                            }
                        }
                    }
                    entries.push_back({root, false, 0, 0, {}});
                    covered |= (1u << root);
                }

                bool any_present = false;
                uint32_t used_as_ref = 0;
                for (const auto &en : entries) {
                    if (en.present) {
                        any_present = true;
                        used_as_ref |= (1u << en.chan2);
                    }
                }
                if (any_present) {
                    mc_plans.push_back({best_mc_lpc, used_as_ref, std::move(entries)});
                }
            }
        }

        // Fast path: no profitable MC forest exists — encode unique channels once directly with cfg.
        if (mc_plans.empty()) {
            std::vector<BitStreamWriter> indep_ch(static_cast<size_t>(channels));
            BitStreamWriter out_bw;
            out_bw.write_bit(0);
            for (int ch = 0; ch < channels; ch++) {
                if (dup_of[static_cast<size_t>(ch)] >= 0) {
                    indep_ch[static_cast<size_t>(ch)] = indep_ch[static_cast<size_t>(dup_of[static_cast<size_t>(ch)])];
                } else {
                    indep_ch[static_cast<size_t>(ch)] = encode_single_channel_best(
                        raw_c[static_cast<size_t>(ch)], bps, shifts[static_cast<size_t>(ch)], sample_rate, cfg);
                }
                append_bw(out_bw, indep_ch[static_cast<size_t>(ch)]);
            }
            append_bw(fw, out_bw);
            return;
        }

        // Step 2: Rank independent coding vs candidate MC forests with deep_polish=false,
        // then run deep_polish=true ONLY ONCE on the single winning frame topology.
        EncoderConfig rank_cfg = cfg;
        rank_cfg.deep_polish = false;

        std::vector<BitStreamWriter> indep_rank_bw(static_cast<size_t>(channels));
        BitStreamWriter best_bw;
        best_bw.write_bit(0);
        for (int ch = 0; ch < channels; ch++) {
            if (dup_of[static_cast<size_t>(ch)] >= 0) {
                indep_rank_bw[static_cast<size_t>(ch)] =
                    indep_rank_bw[static_cast<size_t>(dup_of[static_cast<size_t>(ch)])];
            } else {
                indep_rank_bw[static_cast<size_t>(ch)] = encode_single_channel_best(
                    raw_c[static_cast<size_t>(ch)], bps, shifts[static_cast<size_t>(ch)], sample_rate, rank_cfg);
            }
            append_bw(best_bw, indep_rank_bw[static_cast<size_t>(ch)]);
        }

        auto encode_mc_plan = [&](const MCForestPlan &plan, const EncoderConfig &ecfg,
                                  const std::vector<BitStreamWriter> *reuse_indep) {
            std::vector<std::vector<int32_t>> work_c(static_cast<size_t>(channels),
                                                     std::vector<int32_t>(static_cast<size_t>(n)));
            for (int ch = 0; ch < channels; ch++) {
                for (int i = 0; i < n; i++) {
                    work_c[static_cast<size_t>(ch)][static_cast<size_t>(i)] =
                        raw_c[static_cast<size_t>(ch)][static_cast<size_t>(i)] >> common_sh;
                }
                inverse_lpc(work_c[static_cast<size_t>(ch)].data(), plan.lpc_mode, n);
            }

            BitStreamWriter bw;
            bw.write_bit(1);
            bw.write_bits(static_cast<uint32_t>(plan.entries.size() - 1), 4);
            for (const auto &en : plan.entries) {
                bw.write_bits(static_cast<uint32_t>(en.chan1), 4);
                bw.write_bit(en.present ? 1u : 0u);
                if (en.present) {
                    bw.write_bits(static_cast<uint32_t>(en.index), 2);
                    bw.write_bits(static_cast<uint32_t>(en.chan2), 4);
                }
            }

            std::vector<int32_t> enc_a(static_cast<size_t>(n));
            std::vector<int32_t> enc_b(static_cast<size_t>(n));
            for (const auto &en : plan.entries) {
                if (en.present && en.index == 1) {
                    Decorrelator::apply_result(en.res, work_c[static_cast<size_t>(en.chan2)].data(),
                                               work_c[static_cast<size_t>(en.chan1)].data(), enc_a.data(), enc_b.data(),
                                               n);
                    encode_channel(enc_a.data(), n, bps, common_sh, plan.lpc_mode, sample_rate, ecfg, bw);
                    encode_channel(enc_b.data(), n, bps, common_sh, plan.lpc_mode, sample_rate, ecfg, bw);
                } else if (en.present) {
                    Decorrelator::apply_result(en.res, work_c[static_cast<size_t>(en.chan2)].data(),
                                               work_c[static_cast<size_t>(en.chan1)].data(), enc_a.data(), enc_b.data(),
                                               n);
                    encode_channel(enc_b.data(), n, bps, common_sh, plan.lpc_mode, sample_rate, ecfg, bw);
                    write_decorrelation_params(en.res, bw);
                } else if ((plan.used_as_ref & (1u << en.chan1)) == 0u) {
                    if (reuse_indep != nullptr) {
                        append_bw(bw, (*reuse_indep)[static_cast<size_t>(en.chan1)]);
                    } else {
                        BitStreamWriter ch_bw =
                            encode_single_channel_best(raw_c[static_cast<size_t>(en.chan1)], bps,
                                                       shifts[static_cast<size_t>(en.chan1)], sample_rate, ecfg);
                        append_bw(bw, ch_bw);
                    }
                } else {
                    encode_channel(work_c[static_cast<size_t>(en.chan1)].data(), n, bps, common_sh, plan.lpc_mode,
                                   sample_rate, ecfg, bw);
                }
            }
            return bw;
        };

        int best_plan_idx = -1; // -1 => independent
        for (size_t pi = 0; pi < mc_plans.size(); pi++) {
            BitStreamWriter mc_bw = encode_mc_plan(mc_plans[pi], rank_cfg, &indep_rank_bw);
            if (mc_bw.get_pos() < best_bw.get_pos()) {
                best_bw = std::move(mc_bw);
                best_plan_idx = static_cast<int>(pi);
            }
        }

        // Step 3: Deep-polish ONLY the single winning multichannel topology.
        if (cfg.deep_polish) {
            if (best_plan_idx < 0) {
                std::vector<BitStreamWriter> pol_ch(static_cast<size_t>(channels));
                BitStreamWriter polished;
                polished.write_bit(0);
                for (int ch = 0; ch < channels; ch++) {
                    if (dup_of[static_cast<size_t>(ch)] >= 0) {
                        pol_ch[static_cast<size_t>(ch)] = pol_ch[static_cast<size_t>(dup_of[static_cast<size_t>(ch)])];
                    } else {
                        pol_ch[static_cast<size_t>(ch)] = encode_single_channel_best(
                            raw_c[static_cast<size_t>(ch)], bps, shifts[static_cast<size_t>(ch)], sample_rate, cfg);
                    }
                    append_bw(polished, pol_ch[static_cast<size_t>(ch)]);
                }
                if (polished.get_pos() < best_bw.get_pos()) best_bw = std::move(polished);
            } else {
                BitStreamWriter polished = encode_mc_plan(mc_plans[static_cast<size_t>(best_plan_idx)], cfg, nullptr);
                if (polished.get_pos() < best_bw.get_pos()) best_bw = std::move(polished);
            }
        }

        append_bw(fw, best_bw);
    }

} // namespace takenc::detail
