// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/tak_encoder.cpp
#include "tak_decoder/constants.hpp"
#include "tak_decoder/seek_index.hpp"
#include "tak_decoder/tak_crc.hpp"
#include "tak_encoder/ape_tag.hpp"
#include "tak_encoder/bitstream_writer.hpp"
#include "tak_encoder/decorrelate.hpp"
#include "tak_encoder/encoder.hpp"
#include "tak_encoder/filter.hpp"
#include "tak_encoder/frame_encoder.hpp"
#include "tak_encoder/md5.hpp"
#include "tak_encoder/subframe.hpp"
#include "tak_encoder/wav_reader.hpp"
#include "takx/psycho.hpp"
#include "takx/worker_pool.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace takenc {
    using takx::PsychoacousticProcessor;
    using takx::PsychoStats;
    using takx::WorkerPool;
    namespace {
        constexpr int64_t kMaxTotalSamples = (1LL << takdecomp::constants::SIZE_SAMPLES_NUM_BITS) - 1;
        constexpr int kMaxFrameNum = (1 << takdecomp::constants::FRAME_HEADER_NO_BITS) - 1;
        constexpr uint64_t kMaxLastFramePos = (1ULL << takdecomp::constants::LAST_FRAME_POS_BITS) - 1ULL;
        constexpr size_t kMaxLastFrameSize = (1u << takdecomp::constants::LAST_FRAME_SIZE_BITS) - 1u;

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
        inline int32_t wrap_bps_diff(int32_t orig, int32_t lossy, int bps) {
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
                                                           int channels, int bps, bool is_float = false) {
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
                        int64_t const q = std::clamp<int64_t>(static_cast<int64_t>(std::llround(d * 8388608.0)),
                                                              -8388608LL, 8388607LL);
                        c[static_cast<size_t>(ch)][static_cast<size_t>(i)] = static_cast<int32_t>(q);
                    } else if (bps == 8) {
                        c[static_cast<size_t>(ch)][static_cast<size_t>(i)] =
                            static_cast<int32_t>(raw_bytes[byte_idx]) - 128;
                    } else if (bps == 16) {
                        uint16_t const u16 =
                            static_cast<uint16_t>(static_cast<uint32_t>(raw_bytes[byte_idx]) |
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
                    encode_channel(diffed[static_cast<size_t>(m)].data(), n, bps, sample_shift, m, sample_rate,
                                   screen_cfg, bw);
                    screened.push_back({bw.get_pos(), m});
                }
                std::sort(screened.begin(), screened.end(),
                          [](const auto &a, const auto &b) { return a.first < b.first; });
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
                encode_channel(diffed[static_cast<size_t>(m)].data(), n, bps, sample_shift, m, sample_rate, rank_cfg,
                               bw);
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

                    bool const halves_differ =
                        (best_dec1.mode != best_dec2.mode) || (best_dec1.shift != best_dec2.shift) ||
                        (best_dec1.factor != best_dec2.factor) || (best_dec1.filter != best_dec2.filter);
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
                shifts[static_cast<size_t>(ch)] =
                    detect_trailing_zero_shift(raw_c[static_cast<size_t>(ch)].data(), n, bps);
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
                        indep_ch[static_cast<size_t>(ch)] =
                            indep_ch[static_cast<size_t>(dup_of[static_cast<size_t>(ch)])];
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
                                                   work_c[static_cast<size_t>(en.chan1)].data(), enc_a.data(),
                                                   enc_b.data(), n);
                        encode_channel(enc_a.data(), n, bps, common_sh, plan.lpc_mode, sample_rate, ecfg, bw);
                        encode_channel(enc_b.data(), n, bps, common_sh, plan.lpc_mode, sample_rate, ecfg, bw);
                    } else if (en.present) {
                        Decorrelator::apply_result(en.res, work_c[static_cast<size_t>(en.chan2)].data(),
                                                   work_c[static_cast<size_t>(en.chan1)].data(), enc_a.data(),
                                                   enc_b.data(), n);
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
                            pol_ch[static_cast<size_t>(ch)] =
                                pol_ch[static_cast<size_t>(dup_of[static_cast<size_t>(ch)])];
                        } else {
                            pol_ch[static_cast<size_t>(ch)] = encode_single_channel_best(
                                raw_c[static_cast<size_t>(ch)], bps, shifts[static_cast<size_t>(ch)], sample_rate, cfg);
                        }
                        append_bw(polished, pol_ch[static_cast<size_t>(ch)]);
                    }
                    if (polished.get_pos() < best_bw.get_pos()) best_bw = std::move(polished);
                } else {
                    BitStreamWriter polished =
                        encode_mc_plan(mc_plans[static_cast<size_t>(best_plan_idx)], cfg, nullptr);
                    if (polished.get_pos() < best_bw.get_pos()) best_bw = std::move(polished);
                }
            }

            append_bw(fw, best_bw);
        }
    } // namespace

    // Encodes a WAV stream whose header the caller has already read and
    // validated; every public entry point validates before calling this.
    static EncodeResult encode_stream_impl(std::istream &is, std::ostream &os, WavInfo wav, const EncoderConfig &cfg,
                                           const ProgressCallback &progress, std::ostream *corr_os);

    EncodeResult Encoder::encode_file(const char *wav_path, const char *tak_path, const EncoderConfig &cfg,
                                      const ProgressCallback &progress) {
        bool const use_lossy = (cfg.lossy_quality >= 0);
        if (cfg.write_correction && !use_lossy) {
            throw std::runtime_error("Hybrid correction file (-c) requires -lossy mode");
        }

        std::ifstream is(wav_path, std::ios::binary);
        if (!is) throw std::runtime_error("Could not open WAV file");

        // Validate before any output is created: a rejected input must not
        // truncate or delete a .tak/.takc that is already there.
        WavInfo wav = read_wav_header(is, cfg.ignore_header_size, use_lossy);
        if (cfg.write_correction && wav.is_float) {
            throw std::runtime_error(
                "Hybrid correction file (-c) requires 8/16/24-bit integer PCM input (32-bit float is lossy-only)");
        }
        if (has_no_audio_samples(wav, is, cfg)) {
            throw std::runtime_error("Input file contains no audio samples");
        }

        std::string corr_path;
        if (cfg.write_correction) {
            corr_path = cfg.correction_file.empty() ? (std::string(tak_path) + "c") : cfg.correction_file;
            if (corr_path == std::string(tak_path)) {
                throw std::runtime_error("Hybrid correction file path cannot equal the main TAK output path");
            }
        }

        std::ofstream os(tak_path, std::ios::binary);
        if (!os) throw std::runtime_error("Could not open TAK file for writing");
        // A failed encode must not leave a .tak/.takc behind that looks usable.
        struct OutputGuard {
            std::ofstream &stream;
            const char *path;
            bool active = true;
            bool committed = false;
            ~OutputGuard() {
                if (active && !committed) {
                    stream.close();
                    std::remove(path);
                }
            }
        } guard{os, tak_path, true, false};

        std::ofstream corr_os;
        if (cfg.write_correction) {
            corr_os.open(corr_path, std::ios::binary);
            if (!corr_os) throw std::runtime_error("Could not open TAKC correction file for writing");
        }
        OutputGuard corr_guard{corr_os, corr_path.c_str(), cfg.write_correction, false};

        EncodeResult res =
            encode_stream_impl(is, os, std::move(wav), cfg, progress, cfg.write_correction ? &corr_os : nullptr);
        guard.committed = true;
        corr_guard.committed = true;
        return res;
    }

    EncodeResult Encoder::encode_stream(std::istream &is, std::ostream &os, const EncoderConfig &cfg,
                                        const ProgressCallback &progress, std::ostream *corr_os) {
        bool const use_lossy = (cfg.lossy_quality >= 0);
        if ((cfg.write_correction || corr_os != nullptr) && !use_lossy) {
            throw std::runtime_error("Hybrid correction file (-c) requires -lossy mode");
        }
        WavInfo wav = read_wav_header(is, cfg.ignore_header_size, use_lossy);
        if ((cfg.write_correction || corr_os != nullptr) && wav.is_float) {
            throw std::runtime_error(
                "Hybrid correction file (-c) requires 8/16/24-bit integer PCM input (32-bit float is lossy-only)");
        }
        if (has_no_audio_samples(wav, is, cfg)) {
            throw std::runtime_error("Input file contains no audio samples");
        }
        return encode_stream_impl(is, os, std::move(wav), cfg, progress, corr_os);
    }

    static EncodeResult encode_stream_impl(std::istream &is, std::ostream &os, WavInfo wav, const EncoderConfig &cfg,
                                           const ProgressCallback &progress, std::ostream *corr_os) {
        int const channels = wav.channels;
        int const bps = wav.bps;
        int const src_bps = (wav.src_bps > 0) ? wav.src_bps : bps;
        int const sample_rate = static_cast<int>(wav.sample_rate);
        int const src_block_align = channels * (src_bps / 8);
        bool const unknown_len = cfg.ignore_header_size || wav.unknown_length;
        int64_t total_samples = static_cast<int64_t>(wav.data_size / static_cast<uint64_t>(src_block_align));
        if (unknown_len) {
            total_samples = 0;
        }

        if (has_no_audio_samples(wav, is, cfg)) {
            throw std::runtime_error("Input file contains no audio samples");
        }
        // Fewer bytes than one sample frame declare zero samples, which would
        // write no frames and then underflow the last-frame offset.
        if (!unknown_len && total_samples == 0) {
            throw std::runtime_error("Input file contains no complete audio samples");
        }
        if (total_samples > kMaxTotalSamples) {
            throw std::runtime_error("Input exceeds TAK 35-bit sample count limit");
        }

        bool const use_lossy = (cfg.lossy_quality >= 0);
        bool const write_corr = (use_lossy && corr_os != nullptr);

        // Probe whether output stream supports random-access patching.
        // Never seek std::cout (pipes on Windows UCRT may report tellp() >= 0
        // before failing on seekp()).
        bool os_seekable = false;
        if (&os != &std::cout) {
            std::streampos const p0 = os.tellp();
            if (os.good() && p0 >= 0) {
                os.seekp(p0);
                if (os.good()) os_seekable = true;
            }
            if (!os_seekable) os.clear();
        }
        if (!os_seekable && unknown_len) {
            throw std::runtime_error("Cannot write unknown-length (-ihs / streaming stdin) stream to non-seekable "
                                     "stdout; write to a file instead");
        }

        size_t corr_base_offset = 0;
        if (write_corr) {
            std::streampos const cp0 = corr_os->tellp();
            bool corr_seekable = false;
            if (corr_os->good() && cp0 >= 0) {
                corr_os->seekp(cp0);
                if (corr_os->good()) {
                    corr_seekable = true;
                    corr_base_offset = static_cast<size_t>(cp0);
                }
            }
            if (!corr_seekable) {
                throw std::runtime_error("Hybrid correction stream (.takc) must be seekable");
            }
        }

        os.write("tBaK", 4);
        size_t si_md_offset = 0;
        if (os_seekable) {
            std::streampos const si_pos = os.tellp();
            if (!os || si_pos < 0) throw std::runtime_error("Failed to write TAK header");
            si_md_offset = static_cast<size_t>(si_pos);
        } else if (!os) {
            throw std::runtime_error("Failed to write TAK header");
        }

        uint32_t channel_mask = 0;
        if (wav.fmt_chunk.size() >= 40 && wav.fmt_chunk[0] == 0xFE && wav.fmt_chunk[1] == 0xFF) {
            // Extensible format (explicit unsigned little-endian unpack).
            channel_mask = static_cast<uint32_t>(wav.fmt_chunk[20]) | (static_cast<uint32_t>(wav.fmt_chunk[21]) << 8) |
                           (static_cast<uint32_t>(wav.fmt_chunk[22]) << 16) |
                           (static_cast<uint32_t>(wav.fmt_chunk[23]) << 24);
        }

        // Capture by value so background worker threads never touch stack references.
        auto write_format_info = [channels, bps, channel_mask](BitStreamWriter &fw) {
            if (channels > 2) {
                fw.write_bits(1, 1); // has_extended_format = 1
                fw.write_bits(static_cast<uint32_t>(bps - 1), takdecomp::constants::FORMAT_VALID_BITS);
                if (channel_mask != 0u) {
                    fw.write_bits(1, 1); // has_channel_layout = 1

                    constexpr uint32_t tak_channel_layouts[19] = {
                        0,     0x1,   0x2,   0x4,    0x8,    0x10,   0x20,   0x40,    0x80,   0x100,
                        0x200, 0x400, 0x800, 0x1000, 0x2000, 0x4000, 0x8000, 0x10000, 0x20000};

                    // Never write more than `channels` entries even if channel_mask
                    // has extra bits set, otherwise StreamInfo desynchronizes.
                    int written_channels = 0;
                    for (int i = 1; i < 19 && written_channels < channels; i++) {
                        if ((channel_mask & tak_channel_layouts[i]) != 0u) {
                            fw.write_bits(static_cast<uint32_t>(i), takdecomp::constants::FORMAT_CH_LAYOUT_BITS);
                            written_channels++;
                        }
                    }
                    // If channel_mask has fewer bits than channels, pad with 0s.
                    while (written_channels < channels) {
                        fw.write_bits(0, takdecomp::constants::FORMAT_CH_LAYOUT_BITS);
                        written_channels++;
                    }
                } else {
                    fw.write_bits(0, 1); // has_channel_layout = 0
                }
            } else {
                fw.write_bits(0, 1); // has_extended_format = 0
            }
        };

        int frame_samples = 0;
        int frame_size_type = 0;
        select_frame_size(sample_rate, bps, cfg, frame_samples, frame_size_type);

        int const recorded_profile = std::clamp(cfg.preset, 0, 5);

        auto write_si = [&](int64_t ts, int frame_size_type_val, int profile_val) {
            BitStreamWriter si_gb;
            takdecomp::CodecType const codec =
                (channels > 2) ? takdecomp::CodecType::MultiChannel : takdecomp::CodecType::MonoStereo;
            si_gb.write_bits(static_cast<uint32_t>(codec), takdecomp::constants::ENCODER_CODEC_BITS);
            si_gb.write_bits(static_cast<uint32_t>(profile_val), takdecomp::constants::ENCODER_PROFILE_BITS);

            si_gb.write_bits(static_cast<uint32_t>(frame_size_type_val),
                             takdecomp::constants::SIZE_FRAME_DURATION_BITS);
            si_gb.write_bits64(static_cast<uint64_t>(ts), takdecomp::constants::SIZE_SAMPLES_NUM_BITS);
            si_gb.write_bits(0, takdecomp::constants::FORMAT_DATA_TYPE_BITS);
            si_gb.write_bits(static_cast<uint32_t>(sample_rate - takdecomp::constants::SAMPLE_RATE_MIN),
                             takdecomp::constants::FORMAT_SAMPLE_RATE_BITS);
            si_gb.write_bits(static_cast<uint32_t>(bps - takdecomp::constants::BPS_MIN),
                             takdecomp::constants::FORMAT_BPS_BITS);
            si_gb.write_bits(static_cast<uint32_t>(channels - takdecomp::constants::CHANNELS_MIN),
                             takdecomp::constants::FORMAT_CHANNEL_BITS);
            write_format_info(si_gb);
            si_gb.align_write_bits();
            return si_gb;
        };

        BitStreamWriter si_gb = write_si(total_samples, frame_size_type, recorded_profile);
        std::vector<uint8_t> si_payload = si_gb.get_data();
        uint32_t const si_crc = takdecomp::compute_crc24(si_payload.data(), si_payload.size());
        si_payload.push_back(static_cast<uint8_t>((si_crc >> 16) & 0xFFu));
        si_payload.push_back(static_cast<uint8_t>((si_crc >> 8) & 0xFFu));
        si_payload.push_back(static_cast<uint8_t>(si_crc & 0xFFu));
        write_metadata_block(os, 0x01, si_payload.data(), si_payload.size());

        size_t last_frame_md_offset = 0;
        if (os_seekable) {
            std::streampos const lf_pos = os.tellp();
            if (!os || lf_pos < 0) throw std::runtime_error("Failed to write TAK metadata");
            last_frame_md_offset = static_cast<size_t>(lf_pos) + 4; // Skip type (1 byte) and size (3 bytes)
            uint8_t const lf_placeholder[11] = {0};
            write_metadata_block(os, 0x07, lf_placeholder, 11);
        }

        // [patch][minor][major][eval<<4 | preset]: matches the reference Takc.exe layout.
        uint8_t const enc_preset_byte =
            static_cast<uint8_t>(((std::clamp(cfg.eval_level, 0, 2) & 0x0F) << 4) | (recorded_profile & 0x0F));
        uint8_t enc_info[7] = {0x03, 0x03, 0x02, enc_preset_byte, 0, 0, 0};
        uint32_t const enc_crc = takdecomp::compute_crc24(enc_info, 4);
        enc_info[4] = static_cast<uint8_t>((enc_crc >> 16) & 0xFFu);
        enc_info[5] = static_cast<uint8_t>((enc_crc >> 8) & 0xFFu);
        enc_info[6] = static_cast<uint8_t>(enc_crc & 0xFFu);
        write_metadata_block(os, 0x04, enc_info, 7);

        // Skip SimpleWaveData for float inputs because TAK stores 24-bit integer PCM
        // (restoring a float WAVE header over 24-bit int PCM would corrupt the WAV).
        bool wrote_simple_wave_data = false;
        if (cfg.wave_metadata_mode != 0 && !wav.is_float) {
            // "Simple wave data": the source file's bytes before and after the
            // PCM payload ([head:24][tail:24][head][tail][crc]), so a decoder can
            // reproduce the original WAV byte for byte.
            const std::vector<uint8_t> &head = wav.header_data;
            std::vector<uint8_t> tail;
            bool is_seekable = false;

            if (!unknown_len && &is != &std::cin) {
                std::streampos const after_header = is.tellg();
                if (after_header >= 0) {
                    is_seekable = true;
                    int64_t const data_bytes = total_samples * src_block_align;
                    is.seekg(0, std::ios::end);
                    std::streampos const end_pos = is.tellg();
                    if (end_pos >= after_header) {
                        int64_t const tail_size = static_cast<int64_t>(end_pos - after_header) - data_bytes;
                        if (tail_size > 0 && static_cast<uint64_t>(tail_size) <= 0xFFFFF0u) {
                            is.seekg(after_header + static_cast<std::streamoff>(data_bytes), std::ios::beg);
                            tail.resize(static_cast<size_t>(tail_size));
                            is.read(reinterpret_cast<char *>(tail.data()), static_cast<std::streamsize>(tail_size));
                        }
                    }
                    is.clear();
                    is.seekg(after_header, std::ios::beg);
                } else {
                    is.clear();
                }
            }

            size_t const max_wm_bytes = (cfg.wave_metadata_mode == 1)
                                            ? static_cast<size_t>(1048576u)
                                            : static_cast<size_t>(std::clamp(cfg.wave_metadata_mode, 46, 1048576));

            // -ihs or a non-seekable pipe cannot read trailing WAV chunks, so do not
            // embed the source RIFF header (whose riffSize might include unread tail chunks);
            // the decoder synthesises an exact header from StreamInfo instead.
            if (!unknown_len && is_seekable && head.size() + tail.size() <= max_wm_bytes &&
                6 + head.size() + tail.size() <= 0xFFFFF0u) {
                std::vector<uint8_t> swd(6 + head.size() + tail.size());
                auto put24 = [&swd](size_t off, size_t v) {
                    swd[off] = static_cast<uint8_t>(v & 0xFFu);
                    swd[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
                    swd[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
                };
                put24(0, head.size());
                put24(3, tail.size());
                std::memcpy(swd.data() + 6, head.data(), head.size());
                if (!tail.empty()) {
                    std::memcpy(swd.data() + 6 + head.size(), tail.data(), tail.size());
                }

                uint32_t const swd_crc = takdecomp::compute_crc24(swd.data(), swd.size());
                swd.push_back(static_cast<uint8_t>((swd_crc >> 16) & 0xFFu));
                swd.push_back(static_cast<uint8_t>((swd_crc >> 8) & 0xFFu));
                swd.push_back(static_cast<uint8_t>(swd_crc & 0xFFu));
                write_metadata_block(os, 0x03, swd.data(), swd.size());
                wrote_simple_wave_data = true;
            }
        }

        bool const exact_file_guaranteed = (!use_lossy || write_corr) && wrote_simple_wave_data;
        if (cfg.require_exact_file && !exact_file_guaranteed) {
            throw std::runtime_error(
                "Strict archival mode (--strict-archival) requires exact whole-file WAV preservation "
                "(requires lossless or hybrid -c mode, integer PCM, seekable known-length input, and WAV metadata <= "
                "-wm limit)");
        }

        // Optional CRC-24-protected SeekTable (0x02) placeholder when total_samples is known up front.
        size_t seek_table_md_offset = 0;
        uint16_t seek_interval = 0;
        size_t seek_expected_entries = 0;
        std::vector<takdecomp::SeekIndex::Entry> seek_entries;
        if (cfg.write_seek_table && os_seekable && !unknown_len && total_samples > 0 && frame_samples > 0) {
            seek_interval = static_cast<uint16_t>(std::clamp(cfg.seek_interval_frames, 1, 65535));
            uint64_t const exp_frames =
                (static_cast<uint64_t>(total_samples) + static_cast<uint64_t>(frame_samples) - 1u) /
                static_cast<uint64_t>(frame_samples);
            size_t const exp_entries = static_cast<size_t>((exp_frames + seek_interval - 1u) / seek_interval);
            size_t const st_bytes = 15u + exp_entries * 12u;
            if (exp_entries > 0 && st_bytes <= 0xFFFFF0u) {
                std::streampos const sp = os.tellp();
                if (!os || sp < 0) throw std::runtime_error("Failed to write SeekTable placeholder");
                seek_table_md_offset = static_cast<size_t>(sp);
                seek_expected_entries = exp_entries;
                seek_entries.reserve(exp_entries);
                std::vector<uint8_t> st_placeholder(st_bytes, 0);
                write_metadata_block(os, static_cast<uint8_t>(takdecomp::MetaDataType::SeekTable),
                                     st_placeholder.data(), st_placeholder.size());
            }
        }

        // 0x06 in TAK is MD5, which causes ffmpeg to fail if size != 19.
        // Auto-enable MD5 on seekable main .tak when writing a hybrid .takc sidecar.
        bool const write_main_md5 = (cfg.write_md5 || write_corr) && os_seekable;
        bool const need_md5 = write_main_md5 || (use_lossy && cfg.verify) || write_corr;

        size_t md5_md_offset = 0;
        if (write_main_md5) {
            std::streampos const mp = os.tellp();
            if (!os || mp < 0) throw std::runtime_error("Failed to write MD5 metadata placeholder");
            md5_md_offset = static_cast<size_t>(mp);
            uint8_t md5_placeholder[23] = {0};
            md5_placeholder[0] = 0x06; // Type MD5
            md5_placeholder[1] = 19;   // Size LE (16 + 3)
            os.write(reinterpret_cast<const char *>(md5_placeholder), 23);
        }

        os.write("\x00\x00\x00\x00", 4);

        size_t audio_start_offset = 0;
        if (os_seekable) {
            std::streampos const audio_start_pos = os.tellp();
            if (!os || audio_start_pos < 0) throw std::runtime_error("Failed to write TAK metadata end marker");
            audio_start_offset = static_cast<size_t>(audio_start_pos);
        } else if (!os) {
            throw std::runtime_error("Failed to write TAK metadata end marker");
        }
        size_t last_frame_start = 0;
        size_t last_frame_size = 0;

        // Hybrid .takc correction stream header & embedded TAK 2.3.3 metadata.
        size_t corr_si_md_offset = 0;
        size_t corr_lf_md_offset = 0;
        size_t corr_md5_md_offset = 0;
        size_t corr_audio_start_offset = 0;
        size_t corr_last_frame_start = 0;
        size_t corr_last_frame_size = 0;
        EncoderConfig corr_cfg;
        if (write_corr) {
            corr_cfg.preset = 0;
            corr_cfg.eval_level = 0;
            corr_cfg.max_filter_order_idx = 3; // up to 16 taps (fast & optimal for noise-shaped residuals)
            corr_cfg.max_frame_lpc_mode = 1;
            corr_cfg.exact_frame_candidates = 1;
            corr_cfg.try_burg = false;
            corr_cfg.try_tukey = false;
            corr_cfg.try_size7 = false;
            corr_cfg.fast_split_screen = true;
            corr_cfg.deep_polish = false;
            corr_cfg.refinement_passes = 0;
            corr_cfg.refinement_taps = 0;
            corr_cfg.test_filters = true;
            corr_cfg.test_subframe_splits = true;
            corr_cfg.try_mc_decorr = true;
            corr_cfg.lossy_quality = -1;
            corr_cfg.write_md5 = true;
            corr_cfg.wave_metadata_mode = 0;
            corr_cfg.threads = cfg.threads;

            uint8_t const takc_placeholder[43] = {0};
            corr_os->write(reinterpret_cast<const char *>(takc_placeholder), 43);
            corr_os->write("tBaK", 4);
            std::streampos const csi_pos = corr_os->tellp();
            if (!*corr_os || csi_pos < 0) throw std::runtime_error("Failed to write TAKC header");
            corr_si_md_offset = static_cast<size_t>(csi_pos);

            BitStreamWriter csi_gb = write_si(total_samples, frame_size_type, 0);
            std::vector<uint8_t> csi_payload = csi_gb.get_data();
            uint32_t const csi_crc = takdecomp::compute_crc24(csi_payload.data(), csi_payload.size());
            csi_payload.push_back(static_cast<uint8_t>((csi_crc >> 16) & 0xFFu));
            csi_payload.push_back(static_cast<uint8_t>((csi_crc >> 8) & 0xFFu));
            csi_payload.push_back(static_cast<uint8_t>(csi_crc & 0xFFu));
            write_metadata_block(*corr_os, 0x01, csi_payload.data(), csi_payload.size());

            std::streampos const clf_pos = corr_os->tellp();
            if (!*corr_os || clf_pos < 0) throw std::runtime_error("Failed to write TAKC metadata");
            corr_lf_md_offset = static_cast<size_t>(clf_pos) + 4;
            uint8_t const clf_placeholder[11] = {0};
            write_metadata_block(*corr_os, 0x07, clf_placeholder, 11);

            uint8_t cenc_info[7] = {0x03, 0x03, 0x02, 0x00, 0, 0, 0};
            uint32_t const cenc_crc = takdecomp::compute_crc24(cenc_info, 4);
            cenc_info[4] = static_cast<uint8_t>((cenc_crc >> 16) & 0xFFu);
            cenc_info[5] = static_cast<uint8_t>((cenc_crc >> 8) & 0xFFu);
            cenc_info[6] = static_cast<uint8_t>(cenc_crc & 0xFFu);
            write_metadata_block(*corr_os, 0x04, cenc_info, 7);

            std::streampos const cmp = corr_os->tellp();
            if (!*corr_os || cmp < 0) throw std::runtime_error("Failed to write TAKC MD5 placeholder");
            corr_md5_md_offset = static_cast<size_t>(cmp);
            uint8_t cmd5_placeholder[23] = {0};
            cmd5_placeholder[0] = 0x06;
            cmd5_placeholder[1] = 19;
            corr_os->write(reinterpret_cast<const char *>(cmd5_placeholder), 23);

            corr_os->write("\x00\x00\x00\x00", 4);
            std::streampos const ca_pos = corr_os->tellp();
            if (!*corr_os || ca_pos < 0) throw std::runtime_error("Failed to write TAKC metadata end");
            corr_audio_start_offset = static_cast<size_t>(ca_pos);
        }

        int64_t remaining_samples = total_samples;
        int frame_num = 0;
        MD5 md5;
        MD5 orig_md5;
        MD5 err_md5;

        struct FrameRes {
            std::vector<uint8_t> data;
            bool is_last = false;
        };
        struct FramePairRes {
            FrameRes main;
            FrameRes corr;
            bool has_corr = false;
        };

        uint64_t const header_total_samples = unknown_len ? 0ULL : static_cast<uint64_t>(total_samples);

        std::unique_ptr<PsychoacousticProcessor> psycho;
        if (use_lossy) {
            psycho = std::make_unique<PsychoacousticProcessor>(sample_rate, channels, bps, cfg.lossy_quality);
        }

        // Embed periodic StreamInfo every ~2 seconds when SeekTable/random access is enabled
        // (matching Reference Takc.exe's mid-stream sync behavior).
        int const info_interval_frames =
            (cfg.write_seek_table && frame_samples > 0) ? std::max(1, (2 * sample_rate) / frame_samples) : 0;

        auto encode_frame_with_cfg = [channels, bps, sample_rate, header_total_samples, frame_size_type,
                                      write_format_info](std::vector<std::vector<int32_t>> c, int current_frame_samples,
                                                         int f_num, bool is_last, const EncoderConfig &ecfg,
                                                         int profile_val, bool embed_info) -> FrameRes {
            Encoder::ScopedEntropyOptions const entropy_guard(ecfg.max_lpc_mode, ecfg.exact_entropy_search);
            BitStreamWriter fw;
            fw.reserve(static_cast<size_t>(current_frame_samples) * static_cast<size_t>(channels) *
                           static_cast<size_t>(bps / 8) +
                       64u);
            fw.write_bits(takdecomp::constants::FRAME_HEADER_SYNC_ID, takdecomp::constants::FRAME_HEADER_SYNC_ID_BITS);
            uint32_t flags = 0;
            if (is_last) flags |= takdecomp::constants::FRAME_FLAG_IS_LAST;
            if (f_num == 0 || embed_info) flags |= takdecomp::constants::FRAME_FLAG_HAS_INFO;
            fw.write_bits(flags, takdecomp::constants::FRAME_HEADER_FLAGS_BITS);
            fw.write_bits(static_cast<uint32_t>(f_num), takdecomp::constants::FRAME_HEADER_NO_BITS);
            if (is_last) {
                fw.write_bits(static_cast<uint32_t>(current_frame_samples - 1),
                              takdecomp::constants::FRAME_HEADER_SAMPLE_COUNT_BITS);
                fw.write_bits(0, 2);
            }
            if (f_num == 0 || embed_info) {
                fw.write_bits(static_cast<uint32_t>(channels > 2 ? takdecomp::CodecType::MultiChannel
                                                                 : takdecomp::CodecType::MonoStereo),
                              takdecomp::constants::ENCODER_CODEC_BITS);
                fw.write_bits(static_cast<uint32_t>(profile_val), takdecomp::constants::ENCODER_PROFILE_BITS);
                fw.write_bits(static_cast<uint32_t>(frame_size_type), takdecomp::constants::SIZE_FRAME_DURATION_BITS);
                fw.write_bits64(header_total_samples, takdecomp::constants::SIZE_SAMPLES_NUM_BITS);
                fw.write_bits(0, takdecomp::constants::FORMAT_DATA_TYPE_BITS); // PCM
                fw.write_bits(static_cast<uint32_t>(sample_rate - takdecomp::constants::SAMPLE_RATE_MIN),
                              takdecomp::constants::FORMAT_SAMPLE_RATE_BITS);
                fw.write_bits(static_cast<uint32_t>(bps - takdecomp::constants::BPS_MIN),
                              takdecomp::constants::FORMAT_BPS_BITS);
                fw.write_bits(static_cast<uint32_t>(channels - takdecomp::constants::CHANNELS_MIN),
                              takdecomp::constants::FORMAT_CHANNEL_BITS);
                write_format_info(fw);
                fw.write_bits(0, 6);
            }
            fw.align_write_bits();
            size_t const header_bytes = fw.get_position_bytes();
            uint32_t const header_crc = takdecomp::compute_crc24(fw.get_data().data(), header_bytes);
            fw.write_bits((header_crc >> 16) & 0xffu, 8);
            fw.write_bits((header_crc >> 8) & 0xffu, 8);
            fw.write_bits(header_crc & 0xffu, 8);

            if (current_frame_samples < 16) {
                // Short frames (< 16 samples) are written verbatim as plain PCM.
                for (int ch = 0; ch < channels; ch++) {
                    for (int i = 0; i < current_frame_samples; i++) {
                        fw.write_bits(static_cast<uint32_t>(c[static_cast<size_t>(ch)][static_cast<size_t>(i)]), bps);
                    }
                }
            } else if (channels == 1) {
                int const sh = detect_trailing_zero_shift(c[0].data(), current_frame_samples, bps);
                BitStreamWriter ch_bw = encode_single_channel_best(c[0], bps, sh, sample_rate, ecfg);
                size_t const total = ch_bw.get_pos();
                size_t const full_b = total / 8;
                int const rem_b = static_cast<int>(total % 8);
                ch_bw.align_write_bits();
                const auto &bytes = ch_bw.get_data();
                for (size_t bi = 0; bi < full_b; bi++) fw.write_bits(bytes[bi], 8);
                if (rem_b > 0) fw.write_bits(bytes[full_b], rem_b);
            } else if (channels == 2) {
                encode_stereo_payload(c, current_frame_samples, bps, sample_rate, ecfg, fw);
            } else {
                encode_multichannel_payload(c, channels, current_frame_samples, bps, sample_rate, ecfg, fw);
            }

            fw.align_write_bits();
            size_t const frame_size = fw.get_position_bytes();
            size_t const payload_size = frame_size - (header_bytes + 3u);
            uint32_t const frame_crc = takdecomp::compute_crc24(fw.get_data().data() + header_bytes + 3u, payload_size);
            fw.write_bits((frame_crc >> 16) & 0xffu, 8);
            fw.write_bits((frame_crc >> 8) & 0xffu, 8);
            fw.write_bits(frame_crc & 0xffu, 8);

            return {std::move(fw.get_data()), is_last};
        };

        auto encode_frame_pair = [cfg, recorded_profile, corr_cfg, info_interval_frames, encode_frame_with_cfg](
                                     std::vector<std::vector<int32_t>> main_c, std::vector<std::vector<int32_t>> corr_c,
                                     bool has_corr, int current_frame_samples, int f_num,
                                     bool is_last) -> FramePairRes {
            bool const embed = (f_num == 0) || (info_interval_frames > 0 && (f_num % info_interval_frames) == 0);
            FramePairRes out;
            out.main = encode_frame_with_cfg(std::move(main_c), current_frame_samples, f_num, is_last, cfg,
                                             recorded_profile, embed);
            if (has_corr) {
                out.corr = encode_frame_with_cfg(std::move(corr_c), current_frame_samples, f_num, is_last, corr_cfg, 0,
                                                 f_num == 0);
                out.has_corr = true;
            }
            return out;
        };

        auto process_frame_raw = [channels, bps, cfg, recorded_profile, info_interval_frames, encode_frame_with_cfg](
                                     const std::vector<uint8_t> &raw_bytes, int current_frame_samples, int f_num,
                                     bool is_last) -> FramePairRes {
            bool const embed = (f_num == 0) || (info_interval_frames > 0 && (f_num % info_interval_frames) == 0);
            auto c = unpack_pcm_frame(raw_bytes, current_frame_samples, channels, bps, false);
            FramePairRes out;
            out.main = encode_frame_with_cfg(std::move(c), current_frame_samples, f_num, is_last, cfg, recorded_profile,
                                             embed);
            out.has_corr = false;
            return out;
        };

        int const hw_threads = static_cast<int>(std::thread::hardware_concurrency());
        int const eff_threads = (cfg.threads <= 0) ? std::clamp(hw_threads > 0 ? hw_threads : 1, 1, 8) : cfg.threads;
        size_t const max_in_flight = static_cast<size_t>(std::max(1, eff_threads));
        // Persistent bounded-queue worker pool (created lazily only on multi-frame streams).
        std::unique_ptr<WorkerPool> pool;
        auto get_pool = [&]() -> WorkerPool & {
            if (!pool) {
                pool = std::make_unique<WorkerPool>(static_cast<size_t>(eff_threads), max_in_flight * 2u);
            }
            return *pool;
        };
        std::deque<std::future<FramePairRes>> futures;
        int64_t real_total_samples = 0;
        bool wrote_last_frame = false;
        uint32_t written_frame_num = 0;

        auto write_frame_result = [&](const FramePairRes &res) {
            if (os_seekable) {
                bool const need_pos = res.main.is_last || (seek_table_md_offset > 0 && seek_interval > 0 &&
                                                           (written_frame_num % seek_interval) == 0 &&
                                                           seek_entries.size() < seek_expected_entries);
                if (need_pos) {
                    std::streampos const lp = os.tellp();
                    if (!os || lp < 0) throw std::runtime_error("Failed to query TAK output stream position");
                    size_t const fpos = static_cast<size_t>(lp);
                    if (seek_table_md_offset > 0 && seek_interval > 0 && (written_frame_num % seek_interval) == 0 &&
                        seek_entries.size() < seek_expected_entries) {
                        seek_entries.push_back({written_frame_num, static_cast<uint64_t>(fpos - audio_start_offset)});
                    }
                    if (res.main.is_last) {
                        last_frame_start = fpos;
                        last_frame_size = res.main.data.size();
                    }
                }
            }
            if (res.main.is_last) wrote_last_frame = true;
            os.write(reinterpret_cast<const char *>(res.main.data.data()),
                     static_cast<std::streamsize>(res.main.data.size()));
            if (!os) throw std::runtime_error("Failed to write TAK frame");

            if (res.has_corr && corr_os != nullptr) {
                if (res.corr.is_last) {
                    std::streampos const clp = corr_os->tellp();
                    if (!*corr_os || clp < 0) throw std::runtime_error("Failed to query TAKC output stream position");
                    corr_last_frame_start = static_cast<size_t>(clp);
                    corr_last_frame_size = res.corr.data.size();
                }
                corr_os->write(reinterpret_cast<const char *>(res.corr.data.data()),
                               static_cast<std::streamsize>(res.corr.data.size()));
                if (!*corr_os) throw std::runtime_error("Failed to write TAKC correction frame");
            }
            written_frame_num++;
        };

        // Helper: read one frame of raw PCM bytes from the WAV stream.
        struct ReadFrame {
            std::vector<uint8_t> raw_bytes;
            std::vector<std::vector<int32_t>> samples;
            int n_samples = 0;
            bool is_last = false;
        };
        auto read_next_frame = [&](ReadFrame &out) -> bool {
            if (!unknown_len && remaining_samples <= 0) return false;

            int current_frame_samples =
                unknown_len ? frame_samples
                            : static_cast<int>(std::min(static_cast<int64_t>(frame_samples), remaining_samples));

            std::vector<uint8_t> raw_bytes(static_cast<size_t>(current_frame_samples) *
                                           static_cast<size_t>(src_block_align));
            is.read(reinterpret_cast<char *>(raw_bytes.data()), static_cast<std::streamsize>(raw_bytes.size()));
            std::streamsize const bytes_read = is.gcount();
            if (bytes_read <= 0) return false;

            if (static_cast<size_t>(bytes_read) < raw_bytes.size()) {
                // A trailing partial sample cannot be encoded, and truncating it
                // silently would write a short frame without a last-frame mark.
                if (bytes_read % src_block_align != 0) {
                    throw std::runtime_error("Input ends with an incomplete audio sample");
                }
                raw_bytes.resize(static_cast<size_t>(bytes_read));
                current_frame_samples = static_cast<int>(bytes_read / src_block_align);
            }

            real_total_samples += current_frame_samples;
            if (real_total_samples > kMaxTotalSamples) {
                throw std::runtime_error("Input exceeds TAK 35-bit sample count limit");
            }
            if (!unknown_len) remaining_samples -= current_frame_samples;

            // With -ihs / unknown-length pipe nothing follows a full final frame,
            // so end-of-input is what marks it as the last one.
            bool is_last = false;
            if (unknown_len) {
                is_last = (bytes_read < static_cast<std::streamsize>(frame_samples) * src_block_align) ||
                          (is.peek() == std::char_traits<char>::eof());
            } else {
                is_last = remaining_samples <= 0;
            }

            out.raw_bytes = std::move(raw_bytes);
            out.n_samples = current_frame_samples;
            out.is_last = is_last;
            return true;
        };

        if (!use_lossy) {
            while (true) {
                if (frame_num > kMaxFrameNum) {
                    throw std::runtime_error("Input exceeds TAK 21-bit frame count limit");
                }
                ReadFrame rf;
                if (!read_next_frame(rf)) break;

                if (need_md5) md5.update(rf.raw_bytes.data(), rf.raw_bytes.size());

                if (eff_threads > 1 && (!rf.is_last || !futures.empty())) {
                    futures.push_back(get_pool().submit(process_frame_raw, std::move(rf.raw_bytes), rf.n_samples,
                                                        frame_num, rf.is_last));

                    while (futures.size() >= max_in_flight) {
                        FramePairRes const res = futures.front().get();
                        futures.pop_front();
                        write_frame_result(res);
                    }
                } else {
                    FramePairRes const res = process_frame_raw(rf.raw_bytes, rf.n_samples, frame_num, rf.is_last);
                    write_frame_result(res);
                }

                if (progress) {
                    progress(real_total_samples, unknown_len ? real_total_samples : total_samples);
                }

                frame_num++;
                if (rf.is_last) break;
            }
        } else {
            // Optional psychoacoustic lossy pipeline with exact 1-frame lookahead for
            // seamless cross-frame WOLA continuity, deterministic single/multi-thread
            // output, optional hybrid .takc residual generation, and MD5 over exact PCM.
            ReadFrame cur_rf;
            bool has_cur = read_next_frame(cur_rf);
            if (has_cur) {
                cur_rf.samples = unpack_pcm_frame(cur_rf.raw_bytes, cur_rf.n_samples, channels, bps, wav.is_float);
                cur_rf.raw_bytes.clear();
            }

            std::vector<uint8_t> packed_md5_buf;
            std::vector<uint8_t> packed_orig_buf;
            std::vector<uint8_t> packed_err_buf;
            int64_t processed_samples = 0;

            while (has_cur) {
                if (frame_num > kMaxFrameNum) {
                    throw std::runtime_error("Input exceeds TAK 21-bit frame count limit");
                }

                ReadFrame next_rf;
                bool has_next = false;
                if (!cur_rf.is_last) {
                    has_next = read_next_frame(next_rf);
                    if (has_next) {
                        next_rf.samples =
                            unpack_pcm_frame(next_rf.raw_bytes, next_rf.n_samples, channels, bps, wav.is_float);
                        next_rf.raw_bytes.clear();
                    } else {
                        cur_rf.is_last = true;
                    }
                }

                std::vector<std::vector<int32_t>> orig_samples;
                if (write_corr) {
                    orig_samples = cur_rf.samples;
                    pack_pcm_frame(orig_samples, cur_rf.n_samples, channels, bps, packed_orig_buf);
                    orig_md5.update(packed_orig_buf.data(), packed_orig_buf.size());
                }

                psycho->process_frame(cur_rf.samples, has_next ? &next_rf.samples : nullptr,
                                      has_next ? next_rf.n_samples : 0);

                if (need_md5) {
                    pack_pcm_frame(cur_rf.samples, cur_rf.n_samples, channels, bps, packed_md5_buf);
                    md5.update(packed_md5_buf.data(), packed_md5_buf.size());
                }

                std::vector<std::vector<int32_t>> err_samples;
                if (write_corr) {
                    err_samples.assign(static_cast<size_t>(channels),
                                       std::vector<int32_t>(static_cast<size_t>(cur_rf.n_samples)));
                    for (int ch = 0; ch < channels; ch++) {
                        const int32_t *o = orig_samples[static_cast<size_t>(ch)].data();
                        const int32_t *l = cur_rf.samples[static_cast<size_t>(ch)].data();
                        int32_t *e = err_samples[static_cast<size_t>(ch)].data();
                        for (int i = 0; i < cur_rf.n_samples; i++) {
                            e[i] = wrap_bps_diff(o[i], l[i], bps);
                        }
                    }
                    pack_pcm_frame(err_samples, cur_rf.n_samples, channels, bps, packed_err_buf);
                    err_md5.update(packed_err_buf.data(), packed_err_buf.size());
                }

                processed_samples += cur_rf.n_samples;
                bool const was_last = cur_rf.is_last;

                if (eff_threads > 1 && (!was_last || !futures.empty())) {
                    futures.push_back(get_pool().submit(encode_frame_pair, std::move(cur_rf.samples),
                                                        std::move(err_samples), write_corr, cur_rf.n_samples, frame_num,
                                                        was_last));

                    while (futures.size() >= max_in_flight) {
                        FramePairRes const res = futures.front().get();
                        futures.pop_front();
                        write_frame_result(res);
                    }
                } else {
                    FramePairRes const res = encode_frame_pair(std::move(cur_rf.samples), std::move(err_samples),
                                                               write_corr, cur_rf.n_samples, frame_num, was_last);
                    write_frame_result(res);
                }

                if (progress) {
                    progress(processed_samples, unknown_len ? real_total_samples : total_samples);
                }

                frame_num++;
                if (was_last) break;
                cur_rf = std::move(next_rf);
                has_cur = has_next;
            }
        }

        // Flush remaining futures
        while (!futures.empty()) {
            FramePairRes const res = futures.front().get();
            futures.pop_front();
            write_frame_result(res);
        }

        // A stream must end with a frame marked as the last one; if input ran
        // out first there is no valid last-frame offset to record.
        if (!wrote_last_frame || (os_seekable && last_frame_start < audio_start_offset)) {
            throw std::runtime_error("Input ended before a final frame could be encoded");
        }

        if (os_seekable) {
            uint64_t const last_frame_rel = static_cast<uint64_t>(last_frame_start - audio_start_offset);
            if (last_frame_rel > kMaxLastFramePos || last_frame_size > kMaxLastFrameSize) {
                throw std::runtime_error("Last frame metadata exceeds TAK format limits");
            }

            // Patch LastFrame metadata
            if (last_frame_md_offset > 0) {
                os.seekp(static_cast<std::streamoff>(last_frame_md_offset));
                uint8_t lf_data[11];
                lf_data[0] = static_cast<uint8_t>(last_frame_rel & 0xFFu);
                lf_data[1] = static_cast<uint8_t>((last_frame_rel >> 8) & 0xFFu);
                lf_data[2] = static_cast<uint8_t>((last_frame_rel >> 16) & 0xFFu);
                lf_data[3] = static_cast<uint8_t>((last_frame_rel >> 24) & 0xFFu);
                lf_data[4] = static_cast<uint8_t>((last_frame_rel >> 32) & 0xFFu);
                lf_data[5] = static_cast<uint8_t>(last_frame_size & 0xFFu);
                lf_data[6] = static_cast<uint8_t>((last_frame_size >> 8) & 0xFFu);
                lf_data[7] = static_cast<uint8_t>((last_frame_size >> 16) & 0xFFu);

                uint32_t const lf_crc = takdecomp::compute_crc24(lf_data, 8);
                lf_data[8] = static_cast<uint8_t>((lf_crc >> 16) & 0xFFu);
                lf_data[9] = static_cast<uint8_t>((lf_crc >> 8) & 0xFFu);
                lf_data[10] = static_cast<uint8_t>(lf_crc & 0xFFu);
                os.write(reinterpret_cast<const char *>(lf_data), 11);
            }

            // Patch StreamInfo if we didn't know total_samples
            if (unknown_len) {
                os.seekp(static_cast<std::streamoff>(si_md_offset + 4));
                BitStreamWriter new_si_gb = write_si(real_total_samples, frame_size_type, recorded_profile);
                std::vector<uint8_t> new_si_payload = new_si_gb.get_data();
                uint32_t const new_si_crc = takdecomp::compute_crc24(new_si_payload.data(), new_si_payload.size());
                new_si_payload.push_back(static_cast<uint8_t>((new_si_crc >> 16) & 0xFFu));
                new_si_payload.push_back(static_cast<uint8_t>((new_si_crc >> 8) & 0xFFu));
                new_si_payload.push_back(static_cast<uint8_t>(new_si_crc & 0xFFu));
                os.write(reinterpret_cast<const char *>(new_si_payload.data()),
                         static_cast<std::streamsize>(new_si_payload.size()));
            }

            // Patch SeekTable (0x02) if reserved.
            if (seek_table_md_offset > 0 && seek_entries.size() == seek_expected_entries) {
                std::vector<uint8_t> const st_payload = takdecomp::SeekIndex::serialize(seek_entries, seek_interval);
                os.seekp(static_cast<std::streamoff>(seek_table_md_offset + 4));
                os.write(reinterpret_cast<const char *>(st_payload.data()),
                         static_cast<std::streamsize>(st_payload.size()));
            }

            os.seekp(0, std::ios::end);
        }

        if (progress) {
            progress(real_total_samples, real_total_samples);
        }

        if (need_md5) {
            md5.finalize();
            if (write_main_md5 && md5_md_offset > 0) {
                os.seekp(static_cast<std::streamoff>(md5_md_offset + 4));
                auto const digest = md5.digest();
                os.write(reinterpret_cast<const char *>(digest.data()), 16);
                uint32_t const md5_crc = takdecomp::compute_crc24(digest.data(), 16);
                uint8_t const crc_be[3] = {static_cast<uint8_t>((md5_crc >> 16) & 0xffu),
                                           static_cast<uint8_t>((md5_crc >> 8) & 0xffu),
                                           static_cast<uint8_t>(md5_crc & 0xffu)};
                os.write(reinterpret_cast<const char *>(crc_be), 3);
                os.seekp(0, std::ios::end);
            }
        }

        if (cfg.write_ape_tag && !cfg.ape_tags.empty()) {
            ApeTagWriter ape;
            for (const auto &pair : cfg.ape_tags) ape.add_item(pair.first, pair.second);
            std::vector<uint8_t> const ape_data = ape.generate();
            if (!ape_data.empty()) {
                os.write(reinterpret_cast<const char *>(ape_data.data()),
                         static_cast<std::streamsize>(ape_data.size()));
            }
        }

        os.flush();
        if (!os) {
            throw std::runtime_error("Failed to write TAK output");
        }

        if (write_corr) {
            if (corr_last_frame_start < corr_audio_start_offset) {
                throw std::runtime_error("TAKC correction stream ended before a final frame");
            }
            uint64_t const corr_lf_rel = static_cast<uint64_t>(corr_last_frame_start - corr_audio_start_offset);
            if (corr_lf_rel > kMaxLastFramePos || corr_last_frame_size > kMaxLastFrameSize) {
                throw std::runtime_error("TAKC last frame metadata exceeds TAK format limits");
            }

            corr_os->seekp(static_cast<std::streamoff>(corr_lf_md_offset));
            uint8_t clf_data[11];
            clf_data[0] = static_cast<uint8_t>(corr_lf_rel & 0xFFu);
            clf_data[1] = static_cast<uint8_t>((corr_lf_rel >> 8) & 0xFFu);
            clf_data[2] = static_cast<uint8_t>((corr_lf_rel >> 16) & 0xFFu);
            clf_data[3] = static_cast<uint8_t>((corr_lf_rel >> 24) & 0xFFu);
            clf_data[4] = static_cast<uint8_t>((corr_lf_rel >> 32) & 0xFFu);
            clf_data[5] = static_cast<uint8_t>(corr_last_frame_size & 0xFFu);
            clf_data[6] = static_cast<uint8_t>((corr_last_frame_size >> 8) & 0xFFu);
            clf_data[7] = static_cast<uint8_t>((corr_last_frame_size >> 16) & 0xFFu);
            uint32_t const clf_crc = takdecomp::compute_crc24(clf_data, 8);
            clf_data[8] = static_cast<uint8_t>((clf_crc >> 16) & 0xFFu);
            clf_data[9] = static_cast<uint8_t>((clf_crc >> 8) & 0xFFu);
            clf_data[10] = static_cast<uint8_t>(clf_crc & 0xFFu);
            corr_os->write(reinterpret_cast<const char *>(clf_data), 11);

            if (unknown_len) {
                corr_os->seekp(static_cast<std::streamoff>(corr_si_md_offset + 4));
                BitStreamWriter new_csi_gb = write_si(real_total_samples, frame_size_type, 0);
                std::vector<uint8_t> new_csi_payload = new_csi_gb.get_data();
                uint32_t const new_csi_crc = takdecomp::compute_crc24(new_csi_payload.data(), new_csi_payload.size());
                new_csi_payload.push_back(static_cast<uint8_t>((new_csi_crc >> 16) & 0xFFu));
                new_csi_payload.push_back(static_cast<uint8_t>((new_csi_crc >> 8) & 0xFFu));
                new_csi_payload.push_back(static_cast<uint8_t>(new_csi_crc & 0xFFu));
                corr_os->write(reinterpret_cast<const char *>(new_csi_payload.data()),
                               static_cast<std::streamsize>(new_csi_payload.size()));
            }

            orig_md5.finalize();
            err_md5.finalize();
            auto const err_digest = err_md5.digest();
            corr_os->seekp(static_cast<std::streamoff>(corr_md5_md_offset + 4));
            corr_os->write(reinterpret_cast<const char *>(err_digest.data()), 16);
            uint32_t const emd5_crc = takdecomp::compute_crc24(err_digest.data(), 16);
            uint8_t const ecrc_be[3] = {static_cast<uint8_t>((emd5_crc >> 16) & 0xffu),
                                        static_cast<uint8_t>((emd5_crc >> 8) & 0xffu),
                                        static_cast<uint8_t>(emd5_crc & 0xffu)};
            corr_os->write(reinterpret_cast<const char *>(ecrc_be), 3);

            // Patch 43-byte TAKC wrapper header at corr_base_offset.
            uint8_t takc_hdr[43] = {};
            takc_hdr[0] = 'T';
            takc_hdr[1] = 'A';
            takc_hdr[2] = 'K';
            takc_hdr[3] = 'C';
            takc_hdr[4] = 1;    // version 1
            takc_hdr[5] = 0x03; // flags: bit 0 = has_orig_md5, bit 1 = has_lossy_md5
            takc_hdr[6] = static_cast<uint8_t>(bps);
            takc_hdr[7] = static_cast<uint8_t>(channels);
            auto const orig_digest = orig_md5.digest();
            auto const lossy_digest = md5.digest();
            std::memcpy(takc_hdr + 8, orig_digest.data(), 16);
            std::memcpy(takc_hdr + 24, lossy_digest.data(), 16);
            uint32_t const hdr_crc = takdecomp::compute_crc24(takc_hdr, 40);
            takc_hdr[40] = static_cast<uint8_t>((hdr_crc >> 16) & 0xFFu);
            takc_hdr[41] = static_cast<uint8_t>((hdr_crc >> 8) & 0xFFu);
            takc_hdr[42] = static_cast<uint8_t>(hdr_crc & 0xFFu);
            corr_os->seekp(static_cast<std::streamoff>(corr_base_offset));
            corr_os->write(reinterpret_cast<const char *>(takc_hdr), 43);

            corr_os->seekp(0, std::ios::end);
            corr_os->flush();
            if (!*corr_os) {
                throw std::runtime_error("Failed to write TAKC correction output");
            }
        }

        EncodeResult out_res;
        out_res.md5 = need_md5 ? md5.to_string() : "";
        out_res.exact_file_reconstructible = exact_file_guaranteed;
        out_res.total_samples = static_cast<uint64_t>(real_total_samples);
        out_res.total_frames = static_cast<uint64_t>(frame_num);
        if (write_corr) {
            out_res.orig_md5 = orig_md5.to_string();
            out_res.has_correction = true;
        }
        if (use_lossy && psycho) {
            const auto &st = psycho->stats();
            out_res.lossy = true;
            out_res.avg_shift_bits =
                (st.channel_frames > 0u) ? (st.sum_shift_bits / static_cast<double>(st.channel_frames)) : 0.0;
            if (st.sum_error_sq > 0.0 && st.sum_signal_sq > 0.0) {
                out_res.snr_db = 10.0 * std::log10(st.sum_signal_sq / st.sum_error_sq);
            } else {
                out_res.snr_db = 144.0;
            }
        }
        return out_res;
    }

    // ============================================================================
    // Low-Level Raw PCM FrameEncoder API (§6)
    // ============================================================================

    FrameEncoder::FrameEncoder(int sample_rate, int channels, int bps, const EncoderConfig &cfg, uint64_t total_samples,
                               uint32_t channel_mask)
        : sample_rate_(sample_rate), channels_(channels), bps_(bps), total_samples_(total_samples),
          channel_mask_(channel_mask), cfg_(cfg) {
        if (sample_rate_ < 6000 || sample_rate_ > 192000) {
            throw std::invalid_argument("Unsupported TAK sample rate (6000..192000 Hz)");
        }
        if (channels_ < 1 || channels_ > 6) {
            throw std::invalid_argument("Unsupported TAK channel count (1..6)");
        }
        if (bps_ != 8 && bps_ != 16 && bps_ != 24) {
            throw std::invalid_argument("Unsupported TAK bit depth (8, 16, or 24)");
        }
        if (static_cast<int64_t>(total_samples_) > kMaxTotalSamples) {
            throw std::invalid_argument("Total sample count exceeds TAK 35-bit limit");
        }
        select_frame_size(sample_rate_, bps_, cfg_, frame_samples_, frame_size_type_);
    }

    static void write_format_info_bits(BitStreamWriter &fw, int channels, int bps, uint32_t channel_mask) {
        if (channels > 2) {
            fw.write_bits(1, 1);
            fw.write_bits(static_cast<uint32_t>(bps - 1), takdecomp::constants::FORMAT_VALID_BITS);
            if (channel_mask != 0u) {
                fw.write_bits(1, 1);
                constexpr uint32_t tak_channel_layouts[19] = {0,      0x1,    0x2,    0x4,     0x8,    0x10,  0x20,
                                                              0x40,   0x80,   0x100,  0x200,   0x400,  0x800, 0x1000,
                                                              0x2000, 0x4000, 0x8000, 0x10000, 0x20000};
                int written = 0;
                for (int i = 1; i < 19 && written < channels; i++) {
                    if ((channel_mask & tak_channel_layouts[i]) != 0u) {
                        fw.write_bits(static_cast<uint32_t>(i), takdecomp::constants::FORMAT_CH_LAYOUT_BITS);
                        written++;
                    }
                }
                while (written < channels) {
                    fw.write_bits(0, takdecomp::constants::FORMAT_CH_LAYOUT_BITS);
                    written++;
                }
            } else {
                fw.write_bits(0, 1);
            }
        } else {
            fw.write_bits(0, 1);
        }
    }

    std::vector<uint8_t> FrameEncoder::build_container_header(uint64_t total_samples_override) const {
        uint64_t const ts = (total_samples_override > 0) ? total_samples_override : total_samples_;
        int const profile = std::clamp(cfg_.preset, 0, 5);
        BitStreamWriter si_gb;
        takdecomp::CodecType const codec =
            (channels_ > 2) ? takdecomp::CodecType::MultiChannel : takdecomp::CodecType::MonoStereo;
        si_gb.write_bits(static_cast<uint32_t>(codec), takdecomp::constants::ENCODER_CODEC_BITS);
        si_gb.write_bits(static_cast<uint32_t>(profile), takdecomp::constants::ENCODER_PROFILE_BITS);
        si_gb.write_bits(static_cast<uint32_t>(frame_size_type_), takdecomp::constants::SIZE_FRAME_DURATION_BITS);
        si_gb.write_bits64(ts, takdecomp::constants::SIZE_SAMPLES_NUM_BITS);
        si_gb.write_bits(0, takdecomp::constants::FORMAT_DATA_TYPE_BITS);
        si_gb.write_bits(static_cast<uint32_t>(sample_rate_ - takdecomp::constants::SAMPLE_RATE_MIN),
                         takdecomp::constants::FORMAT_SAMPLE_RATE_BITS);
        si_gb.write_bits(static_cast<uint32_t>(bps_ - takdecomp::constants::BPS_MIN),
                         takdecomp::constants::FORMAT_BPS_BITS);
        si_gb.write_bits(static_cast<uint32_t>(channels_ - takdecomp::constants::CHANNELS_MIN),
                         takdecomp::constants::FORMAT_CHANNEL_BITS);
        write_format_info_bits(si_gb, channels_, bps_, channel_mask_);
        si_gb.align_write_bits();

        std::vector<uint8_t> si_payload = si_gb.get_data();
        uint32_t const si_crc = takdecomp::compute_crc24(si_payload.data(), si_payload.size());
        si_payload.push_back(static_cast<uint8_t>((si_crc >> 16) & 0xFFu));
        si_payload.push_back(static_cast<uint8_t>((si_crc >> 8) & 0xFFu));
        si_payload.push_back(static_cast<uint8_t>(si_crc & 0xFFu));

        uint8_t const enc_preset_byte =
            static_cast<uint8_t>(((std::clamp(cfg_.eval_level, 0, 2) & 0x0F) << 4) | (profile & 0x0F));
        uint8_t enc_info[7] = {0x03, 0x03, 0x02, enc_preset_byte, 0, 0, 0};
        uint32_t const enc_crc = takdecomp::compute_crc24(enc_info, 4);
        enc_info[4] = static_cast<uint8_t>((enc_crc >> 16) & 0xFFu);
        enc_info[5] = static_cast<uint8_t>((enc_crc >> 8) & 0xFFu);
        enc_info[6] = static_cast<uint8_t>(enc_crc & 0xFFu);

        std::vector<uint8_t> out;
        out.reserve(64);
        out.insert(out.end(), {'t', 'B', 'a', 'K'});
        auto push_block = [&](uint8_t tag, const uint8_t *p, size_t sz) {
            out.push_back(tag);
            out.push_back(static_cast<uint8_t>(sz & 0xFFu));
            out.push_back(static_cast<uint8_t>((sz >> 8) & 0xFFu));
            out.push_back(static_cast<uint8_t>((sz >> 16) & 0xFFu));
            if (sz > 0) out.insert(out.end(), p, p + sz);
        };
        push_block(0x01, si_payload.data(), si_payload.size());
        push_block(0x04, enc_info, 7);
        push_block(0x00, nullptr, 0);
        return out;
    }

    std::vector<uint8_t> FrameEncoder::encode_planar_frame(const std::vector<std::vector<int32_t>> &planar,
                                                           int n_samples, uint32_t frame_num, bool is_last,
                                                           bool embed_info) const {
        if (static_cast<int>(planar.size()) != channels_ || n_samples <= 0 || n_samples > frame_samples_) {
            throw std::invalid_argument("Invalid planar PCM frame dimensions");
        }
        for (int ch = 0; ch < channels_; ++ch) {
            if (static_cast<int>(planar[static_cast<size_t>(ch)].size()) < n_samples) {
                throw std::invalid_argument("Planar PCM channel buffer shorter than n_samples");
            }
        }
        if (frame_num > static_cast<uint32_t>(kMaxFrameNum)) {
            throw std::invalid_argument("Frame number exceeds TAK 21-bit limit");
        }

        Encoder::ScopedEntropyOptions const entropy_guard(cfg_.max_lpc_mode, cfg_.exact_entropy_search);
        int const profile = std::clamp(cfg_.preset, 0, 5);
        BitStreamWriter fw;
        fw.reserve(static_cast<size_t>(n_samples) * static_cast<size_t>(channels_) * static_cast<size_t>(bps_ / 8) +
                   64u);
        fw.write_bits(takdecomp::constants::FRAME_HEADER_SYNC_ID, takdecomp::constants::FRAME_HEADER_SYNC_ID_BITS);
        uint32_t flags = 0;
        if (is_last) flags |= takdecomp::constants::FRAME_FLAG_IS_LAST;
        if (frame_num == 0 || embed_info) flags |= takdecomp::constants::FRAME_FLAG_HAS_INFO;
        fw.write_bits(flags, takdecomp::constants::FRAME_HEADER_FLAGS_BITS);
        fw.write_bits(frame_num, takdecomp::constants::FRAME_HEADER_NO_BITS);
        if (is_last) {
            fw.write_bits(static_cast<uint32_t>(n_samples - 1), takdecomp::constants::FRAME_HEADER_SAMPLE_COUNT_BITS);
            fw.write_bits(0, 2);
        }
        if (frame_num == 0 || embed_info) {
            fw.write_bits(static_cast<uint32_t>(channels_ > 2 ? takdecomp::CodecType::MultiChannel
                                                              : takdecomp::CodecType::MonoStereo),
                          takdecomp::constants::ENCODER_CODEC_BITS);
            fw.write_bits(static_cast<uint32_t>(profile), takdecomp::constants::ENCODER_PROFILE_BITS);
            fw.write_bits(static_cast<uint32_t>(frame_size_type_), takdecomp::constants::SIZE_FRAME_DURATION_BITS);
            fw.write_bits64(total_samples_, takdecomp::constants::SIZE_SAMPLES_NUM_BITS);
            fw.write_bits(0, takdecomp::constants::FORMAT_DATA_TYPE_BITS);
            fw.write_bits(static_cast<uint32_t>(sample_rate_ - takdecomp::constants::SAMPLE_RATE_MIN),
                          takdecomp::constants::FORMAT_SAMPLE_RATE_BITS);
            fw.write_bits(static_cast<uint32_t>(bps_ - takdecomp::constants::BPS_MIN),
                          takdecomp::constants::FORMAT_BPS_BITS);
            fw.write_bits(static_cast<uint32_t>(channels_ - takdecomp::constants::CHANNELS_MIN),
                          takdecomp::constants::FORMAT_CHANNEL_BITS);
            write_format_info_bits(fw, channels_, bps_, channel_mask_);
            fw.write_bits(0, 6);
        }
        fw.align_write_bits();
        size_t const header_bytes = fw.get_position_bytes();
        uint32_t const header_crc = takdecomp::compute_crc24(fw.get_data().data(), header_bytes);
        fw.write_bits((header_crc >> 16) & 0xffu, 8);
        fw.write_bits((header_crc >> 8) & 0xffu, 8);
        fw.write_bits(header_crc & 0xffu, 8);

        if (n_samples < 16) {
            for (int ch = 0; ch < channels_; ch++) {
                for (int i = 0; i < n_samples; i++) {
                    fw.write_bits(static_cast<uint32_t>(planar[static_cast<size_t>(ch)][static_cast<size_t>(i)]), bps_);
                }
            }
        } else if (channels_ == 1) {
            int const sh = detect_trailing_zero_shift(planar[0].data(), n_samples, bps_);
            BitStreamWriter ch_bw = encode_single_channel_best(planar[0], bps_, sh, sample_rate_, cfg_);
            size_t const total = ch_bw.get_pos();
            size_t const full_b = total / 8;
            int const rem_b = static_cast<int>(total % 8);
            ch_bw.align_write_bits();
            const auto &bytes = ch_bw.get_data();
            for (size_t bi = 0; bi < full_b; bi++) fw.write_bits(bytes[bi], 8);
            if (rem_b > 0) fw.write_bits(bytes[full_b], rem_b);
        } else if (channels_ == 2) {
            encode_stereo_payload(planar, n_samples, bps_, sample_rate_, cfg_, fw);
        } else {
            encode_multichannel_payload(planar, channels_, n_samples, bps_, sample_rate_, cfg_, fw);
        }

        fw.align_write_bits();
        size_t const frame_size = fw.get_position_bytes();
        size_t const payload_size = frame_size - (header_bytes + 3u);
        uint32_t const frame_crc = takdecomp::compute_crc24(fw.get_data().data() + header_bytes + 3u, payload_size);
        fw.write_bits((frame_crc >> 16) & 0xffu, 8);
        fw.write_bits((frame_crc >> 8) & 0xffu, 8);
        fw.write_bits(frame_crc & 0xffu, 8);
        return std::move(fw.get_data());
    }

    std::vector<uint8_t> FrameEncoder::encode_interleaved_frame(std::span<const int32_t> interleaved, int n_samples,
                                                                uint32_t frame_num, bool is_last,
                                                                bool embed_info) const {
        if (n_samples <= 0 || interleaved.size() < static_cast<size_t>(n_samples) * static_cast<size_t>(channels_)) {
            throw std::invalid_argument("Interleaved PCM span shorter than n_samples * channels");
        }
        std::vector<std::vector<int32_t>> planar(static_cast<size_t>(channels_),
                                                 std::vector<int32_t>(static_cast<size_t>(n_samples)));
        size_t idx = 0;
        for (int i = 0; i < n_samples; ++i) {
            for (int ch = 0; ch < channels_; ++ch) {
                planar[static_cast<size_t>(ch)][static_cast<size_t>(i)] = interleaved[idx++];
            }
        }
        return encode_planar_frame(planar, n_samples, frame_num, is_last, embed_info);
    }
} // namespace takenc
