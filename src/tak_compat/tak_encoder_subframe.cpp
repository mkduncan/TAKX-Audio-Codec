// SPDX-License-Identifier: LGPL-2.1-or-later
// parts mirror FFmpeg libavcodec/takdec.c and takdsp.c, Copyright (c) 2012, 2015 Paul B Mahol
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/tak_encoder_subframe.cpp
#include "tak_decoder/constants.hpp"
#include "tak_encoder/encoder.hpp"
#include "tak_encoder/subframe.hpp"
#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

namespace takenc {
    namespace {
        constexpr int kMaxSubframes = 8;
        constexpr int kSplitPointBits = 6;  // each split position in the stream
        constexpr int kBlockHeaderBits = 7; // partition flag + first entropy mode
        constexpr int kFilteredBlockOverheadBits = 56;
        constexpr int64_t kInf64 = 1LL << 50;

        struct SplitPlan {
            std::vector<int> splits; // sample offsets, strictly increasing
            int64_t cost = kInf64;
        };

        // 64-bit prefix sums avoid signed 32-bit overflow when an entropy mode
        // returns kInf on extreme residuals across multiple windows.
        SplitPlan plan_subframe_splits(const int32_t *data, int subframe_size, int subframe_scale) {
            SplitPlan plan;
            if (subframe_scale <= 0 || subframe_size < 2 * subframe_scale) return plan;

            int const last = std::min(63, (subframe_size - subframe_scale) / subframe_scale);
            if (last < 1) return plan;

            int const windows = last + 1; // window j = samples [j*s, (j+1)*s)
            int const npos = windows + 1; // boundary npos-1 is the end of the block
            constexpr int kInfMode = INT_MAX / 4;

            // Determine active mode band across windows so we only prefix-sum
            // relevant modes instead of all 50.
            std::vector<int> nz(static_cast<size_t>(npos), 0);
            int m_lo = 50;
            int m_hi = 1;
            for (int j = 0; j < windows; j++) {
                int const off = j * subframe_scale;
                int const len = std::min(subframe_scale, subframe_size - off);
                int w_mode = 0;
                Encoder::best_single_mode(data + off, len, w_mode);
                if (w_mode == 0) {
                    nz[static_cast<size_t>(j) + size_t{1}] = nz[static_cast<size_t>(j)];
                } else {
                    nz[static_cast<size_t>(j) + size_t{1}] = nz[static_cast<size_t>(j)] + 1;
                    m_lo = std::min(m_lo, w_mode);
                    m_hi = std::max(m_hi, w_mode);
                }
            }
            if (nz[static_cast<size_t>(windows)] == 0) return plan;
            m_lo = std::max(1, m_lo - 2);
            m_hi = std::min(50, m_hi + 2);
            int const n_modes = m_hi - m_lo + 1;

            std::vector<int64_t> pre(static_cast<size_t>(n_modes) * static_cast<size_t>(npos), 0);
            std::vector<int> bad(static_cast<size_t>(n_modes) * static_cast<size_t>(npos), 0);
            for (int mi = 0; mi < n_modes; mi++) {
                int const m = m_lo + mi;
                int64_t *row = pre.data() + static_cast<size_t>(mi) * static_cast<size_t>(npos);
                int *brow = bad.data() + static_cast<size_t>(mi) * static_cast<size_t>(npos);
                int64_t acc = 0;
                int bad_acc = 0;
                for (int j = 0; j < windows; j++) {
                    int const off = j * subframe_scale;
                    int const len = std::min(subframe_scale, subframe_size - off);
                    int const c = Encoder::calc_bits_needed(m, data + off, len);
                    if (c >= kInfMode) {
                        bad_acc++;
                    } else {
                        acc += c;
                    }
                    row[j + 1] = acc;
                    brow[j + 1] = bad_acc;
                }
            }

            std::vector<int64_t> icost(static_cast<size_t>(npos) * static_cast<size_t>(npos), kInf64);
            for (int a = 0; a < windows; a++) {
                for (int b = a + 1; b < npos; b++) {
                    if (nz[static_cast<size_t>(b)] == nz[static_cast<size_t>(a)]) {
                        icost[static_cast<size_t>(a) * static_cast<size_t>(npos) + static_cast<size_t>(b)] = 0;
                        continue;
                    }
                    int64_t best = kInf64;
                    for (int mi = 0; mi < n_modes; mi++) {
                        int const *brow = bad.data() + static_cast<size_t>(mi) * static_cast<size_t>(npos);
                        if (brow[b] != brow[a]) continue;
                        int64_t const *row = pre.data() + static_cast<size_t>(mi) * static_cast<size_t>(npos);
                        int64_t const c = row[b] - row[a];
                        if (c < best) best = c;
                    }
                    icost[static_cast<size_t>(a) * static_cast<size_t>(npos) + static_cast<size_t>(b)] = best;
                }
            }

            int const kmax = std::min(kMaxSubframes, windows);
            int64_t const per_block = kBlockHeaderBits + kFilteredBlockOverheadBits;
            std::vector<int64_t> dp(static_cast<size_t>(kmax + 1) * static_cast<size_t>(npos), kInf64);
            std::vector<int> par(static_cast<size_t>(kmax + 1) * static_cast<size_t>(npos), 0);

            for (int b = 1; b < npos; b++) {
                if (icost[static_cast<size_t>(b)] < kInf64) {
                    dp[static_cast<size_t>(npos) + static_cast<size_t>(b)] = icost[static_cast<size_t>(b)] + per_block;
                }
            }
            for (int k = 2; k <= kmax; k++) {
                int64_t const *prev_row = dp.data() + static_cast<size_t>(k - 1) * static_cast<size_t>(npos);
                for (int b = k; b < npos; b++) {
                    int64_t best = kInf64;
                    int arg = 0;
                    for (int a = k - 1; a < b; a++) {
                        if (prev_row[a] >= kInf64) continue;
                        int64_t const ic =
                            icost[static_cast<size_t>(a) * static_cast<size_t>(npos) + static_cast<size_t>(b)];
                        if (ic >= kInf64) continue;
                        int64_t const c = prev_row[a] + kSplitPointBits + per_block + ic;
                        if (c < best) {
                            best = c;
                            arg = a;
                        }
                    }
                    dp[static_cast<size_t>(k) * static_cast<size_t>(npos) + static_cast<size_t>(b)] = best;
                    par[static_cast<size_t>(k) * static_cast<size_t>(npos) + static_cast<size_t>(b)] = arg;
                }
            }

            int best_k = 1;
            int64_t best_total = dp[static_cast<size_t>(npos) + static_cast<size_t>(npos - 1)];
            for (int k = 2; k <= kmax; k++) {
                int64_t const c =
                    dp[static_cast<size_t>(k) * static_cast<size_t>(npos) + static_cast<size_t>(npos - 1)];
                if (c < best_total) {
                    best_total = c;
                    best_k = k;
                }
            }
            if (best_total >= kInf64) return plan;

            std::vector<int> bounds(static_cast<size_t>(best_k + 1), 0);
            bounds[static_cast<size_t>(best_k)] = npos - 1;
            int b = npos - 1;
            for (int k = best_k; k > 1; k--) {
                b = par[static_cast<size_t>(k) * static_cast<size_t>(npos) + static_cast<size_t>(b)];
                bounds[static_cast<size_t>(k - 1)] = b;
            }

            plan.cost = best_total;
            for (int i = 1; i < best_k; i++) {
                plan.splits.push_back(bounds[static_cast<size_t>(i)] * subframe_scale);
            }
            return plan;
        }

        // Exact global Spectral-MDL Dynamic Programming split proposer (~0.5-1 ms).
        // Computes prefix-sum autocorrelations across all legal subframe_scale
        // blocks and finds the globally optimal k-segment partition for every
        // k = 2..max_segments, explicitly modeling zero warmup cost on reuse (a > 0)
        // vs full warmup cost on the leading subframe (a == 0).
        std::vector<std::vector<int>> plan_spectral_dp(const int32_t *data, int subframe_size, int subframe_scale,
                                                       int max_order, int max_segments) {
            std::vector<std::vector<int>> proposals;
            if (max_segments < 2 || subframe_size < 2 * subframe_scale) return proposals;

            // Every subframe (including the final tail) must be >= subframe_scale
            // samples wide so official Takc.exe accepts every split boundary.
            int const max_cut_unit = std::min(63, (subframe_size - subframe_scale) / subframe_scale);
            if (max_cut_unit < 1) return proposals;
            int const B = max_cut_unit + 1; // blocks 0..B-1; last block absorbs trailing remainder

            uint32_t peak = 0;
            for (int i = 0; i < subframe_size; i++) {
                uint32_t const s = static_cast<uint32_t>(data[i]);
                uint32_t const a = (data[i] < 0) ? (0u - s) : s;
                if (a > peak) peak = a;
            }
            if (peak == 0u) return proposals;
            int sh = 0;
            while ((peak >> sh) > 32767u) sh++;

            std::vector<double> x(static_cast<size_t>(subframe_size));
            for (int i = 0; i < subframe_size; i++) {
                x[static_cast<size_t>(i)] = static_cast<double>(data[i] >> sh);
            }

            constexpr int P = 16;
            std::vector<std::array<double, P + 1>> pref(static_cast<size_t>(B + 1));
            pref[0].fill(0.0);
            auto block_start = [&](int b) { return (b >= B) ? subframe_size : (b * subframe_scale); };

            for (int b = 0; b < B; b++) {
                int const s0 = block_start(b);
                int const s1 = block_start(b + 1);
                auto cur = pref[static_cast<size_t>(b)];
                for (int k = 0; k <= P; k++) {
                    double acc = 0.0;
                    int const start = std::max(s0, k);
                    for (int i = start; i < s1; i++) {
                        acc += x[static_cast<size_t>(i)] * x[static_cast<size_t>(i - k)];
                    }
                    cur[static_cast<size_t>(k)] += acc;
                }
                pref[static_cast<size_t>(b) + size_t{1}] = cur;
            }

            // Precompute exact MDL cost matrix cost[a][b] for all 0 <= a < b <= B.
            int const npos = B + 1;
            constexpr double kInfD = 1e18;
            std::vector<double> seg_c(static_cast<size_t>(npos * npos), kInfD);
            int const p_cap = std::min(P, std::max(4, max_order));

            for (int a = 0; a < B; a++) {
                bool const has_prev = (a > 0);
                int const s0 = block_start(a);
                for (int b = a + 1; b <= B; b++) {
                    int const n = block_start(b) - s0;
                    double r[P + 1]{};
                    for (int k = 0; k <= p_cap; k++) {
                        r[k] = pref[static_cast<size_t>(b)][static_cast<size_t>(k)] -
                               pref[static_cast<size_t>(a)][static_cast<size_t>(k)];
                    }
                    if (r[0] <= 1e-6) {
                        seg_c[static_cast<size_t>(a) * static_cast<size_t>(npos) + static_cast<size_t>(b)] =
                            10.0; // silence segment
                        continue;
                    }
                    double const raw_var = std::max(1.0, r[0] / static_cast<double>(n));
                    double const raw_bpp = std::max(0.5, 0.5 * std::log2(raw_var) + static_cast<double>(sh) + 1.5);
                    double best_c = static_cast<double>(n) * raw_bpp + 16.0; // unfiltered cost

                    r[0] *= 1.0001;
                    int const ord_lim = std::min(p_cap, n - 1);
                    double ac[P]{};
                    double ap[P]{};
                    double E = r[0];
                    for (int i = 0; i < ord_lim; i++) {
                        double sum = r[i + 1];
                        for (int j = 0; j < i; j++) sum += ap[j] * r[i - j];
                        double k = -sum / E;
                        if (!std::isfinite(k) || std::abs(k) >= 0.998) break;
                        for (int j = 0; j < i; j++) ac[j] = ap[j] + k * ap[i - 1 - j];
                        ac[i] = k;
                        E *= (1.0 - k * k);
                        if (E <= 1e-9) {
                            E = 1e-9;
                            break;
                        }
                        for (int j = 0; j <= i; j++) ap[j] = ac[j];

                        int const ord = i + 1;
                        if (ord == 4 || ord == 8 || ord == 12 || ord == 16) {
                            double const var = std::max(1.0, E / static_cast<double>(n));
                            double const bpp = std::max(0.5, 0.5 * std::log2(var) + static_cast<double>(sh) + 1.5);
                            double const desc = 28.0 + 4.5 * static_cast<double>(ord);
                            double c = 0.0;
                            if (has_prev) {
                                c = static_cast<double>(n) * bpp + desc;
                            } else if (n > ord) {
                                double const warm = static_cast<double>(ord) * (raw_bpp + 0.5);
                                c = static_cast<double>(n - ord) * bpp + desc + warm;
                            } else {
                                c = kInfD;
                            }
                            if (c < best_c) best_c = c;
                        }
                    }
                    seg_c[static_cast<size_t>(a) * static_cast<size_t>(npos) + static_cast<size_t>(b)] = best_c;
                }
            }

            int const max_k = std::min({max_segments, kMaxSubframes, B});
            std::vector<double> dp(static_cast<size_t>((max_k + 1) * npos), kInfD);
            std::vector<int> parent(static_cast<size_t>((max_k + 1) * npos), -1);

            for (int b = 1; b <= B; b++) {
                dp[size_t{1} * static_cast<size_t>(npos) + static_cast<size_t>(b)] = seg_c[static_cast<size_t>(b)];
            }
            for (int k = 2; k <= max_k; k++) {
                for (int b = k; b <= B; b++) {
                    double best_v = kInfD;
                    int best_a = -1;
                    for (int a = k - 1; a < b; a++) {
                        double const prev_v = dp[(static_cast<size_t>(k) - size_t{1}) * static_cast<size_t>(npos) +
                                                 static_cast<size_t>(a)];
                        if (prev_v >= kInfD * 0.5) continue;
                        double const v =
                            prev_v +
                            seg_c[static_cast<size_t>(a) * static_cast<size_t>(npos) + static_cast<size_t>(b)] + 6.0;
                        if (v < best_v) {
                            best_v = v;
                            best_a = a;
                        }
                    }
                    dp[static_cast<size_t>(k) * static_cast<size_t>(npos) + static_cast<size_t>(b)] = best_v;
                    parent[static_cast<size_t>(k) * static_cast<size_t>(npos) + static_cast<size_t>(b)] = best_a;
                }
            }

            // Rank k = 2..max_k by DP objective and return the top partitions that
            // actually improve on (or nearly match) the 1-segment spectral MDL cost.
            double const single_cost = dp[size_t{1} * static_cast<size_t>(npos) + static_cast<size_t>(B)];
            std::vector<std::pair<double, int>> k_rank;
            for (int k = 2; k <= max_k; k++) {
                double const c = dp[static_cast<size_t>(k) * static_cast<size_t>(npos) + static_cast<size_t>(B)];
                if (c < single_cost + 32.0) {
                    k_rank.push_back({c, k});
                }
            }
            std::sort(k_rank.begin(), k_rank.end(), [](const auto &a, const auto &b) { return a.first < b.first; });

            int const keep =
                std::min(static_cast<int>(k_rank.size()), (max_segments <= 5) ? 1 : ((max_segments <= 6) ? 2 : 3));
            for (int idx = 0; idx < keep; idx++) {
                int const k = k_rank[static_cast<size_t>(idx)].second;
                std::vector<int> cuts;
                cuts.reserve(static_cast<size_t>(k - 1));
                int cur = B;
                for (int s = k; s >= 2; s--) {
                    cur = parent[static_cast<size_t>(s) * static_cast<size_t>(npos) + static_cast<size_t>(cur)];
                    if (cur <= 0) {
                        cuts.clear();
                        break;
                    }
                    cuts.push_back(cur * subframe_scale);
                }
                if (!cuts.empty()) {
                    std::reverse(cuts.begin(), cuts.end());
                    proposals.push_back(std::move(cuts));
                }
            }
            return proposals;
        }
    } // namespace

    SubframeChoice evaluate_subframe(const int32_t *subframe_data, int subframe_size, int prev_subframe_size, int uval,
                                     const EncoderConfig &cfg) {
        SubframeChoice choice{};
        choice.use_filter = false;

        // Exact cost of no-filter path (using partitioned plan_residues).
        int const nofilter_res_cost = Encoder::plan_residues(subframe_data, subframe_size, uval).cost;
        choice.nofilter_cost = 1 + nofilter_res_cost; // filter_flag(1) + residues
        choice.total_bits = choice.nofilter_cost;

        if (cfg.test_filters) {
            FilterConfig best_filter;
            if (find_best_filter(subframe_data, subframe_size, prev_subframe_size, uval, cfg, best_filter)) {
                int const cpen = (cfg.decode_complexity_lambda > 0.0 && best_filter.filter_order > 0)
                                     ? static_cast<int>(std::llround(cfg.decode_complexity_lambda *
                                                                     static_cast<double>(best_filter.filter_order) *
                                                                     (static_cast<double>(subframe_size) / 1024.0)))
                                     : 0;
                if (best_filter.total_bits + cpen < choice.nofilter_cost) {
                    choice.use_filter = true;
                    choice.filter = std::move(best_filter);
                    choice.total_bits = choice.filter.total_bits + cpen;
                }
            }
        }

        return choice;
    }

    void write_subframe(const SubframeChoice &choice, const int32_t *subframe_data, int subframe_size,
                        int prev_subframe_size, int uval, BitStreamWriter &fw) {
        if (choice.use_filter) {
            auto const &f = choice.filter;
            // filter flag
            fw.write_bit(1);
            fw.write_bits(static_cast<uint32_t>(f.order_index), 4);

            bool const do_reuse = (prev_subframe_size > 0) && f.reuse_warmup && (f.filter_order <= prev_subframe_size);
            if (prev_subframe_size > 0) {
                fw.write_bit(do_reuse ? 1u : 0u);
            }
            if (!do_reuse) {
                fw.write_bits(static_cast<uint32_t>(f.warmup_lpc_mode), 2);
                Encoder::write_residues(f.warmup_residuals.data(), f.filter_order, uval, fw);
            }

            // dshift
            if (f.dshift > 0) {
                fw.write_bit(1);
                fw.write_bits(static_cast<uint32_t>(f.dshift - 1), 4);
            } else {
                fw.write_bit(0);
            }

            // size
            fw.write_bit(f.size == 7 ? 1u : 0u);
            // filter_quant
            if (f.filter_quant == 10) {
                fw.write_bit(0);
            } else {
                fw.write_bit(1);
                fw.write_bits(static_cast<uint32_t>(10 - f.filter_quant - 1), 3);
            }

            // Predictors with variable bit-width packing for taps >= 4.
            fw.write_bits(static_cast<uint32_t>(f.predictors[0]) & 0x3FFu, 10);
            fw.write_bits(static_cast<uint32_t>(f.predictors[1]) & 0x3FFu, 10);
            {
                int const shift = 10 - f.size;
                uint32_t const mask = (1u << f.size) - 1u;
                fw.write_bits(static_cast<uint32_t>(f.predictors[2] >> shift) & mask, f.size);
                fw.write_bits(static_cast<uint32_t>(f.predictors[3] >> shift) & mask, f.size);
            }
            if (f.filter_order > 4) {
                PredictorPacking const pack = compute_predictor_packing(f.predictors.data(), f.filter_order, f.size);
                int const shift = 10 - f.size;
                int const tmp = f.size - pack.esc1;
                fw.write_bit(static_cast<uint32_t>(pack.esc1));
                int const num_groups = (f.filter_order - 4) / 4;
                for (int g = 0; g < num_groups; g++) {
                    int const x = pack.group_bits[static_cast<size_t>(g)];
                    fw.write_bits(static_cast<uint32_t>(tmp - x), 2);
                    uint32_t const mask = (1u << x) - 1u;
                    for (int j = 0; j < 4; j++) {
                        int const raw =
                            f.predictors[size_t{4} + size_t{4} * static_cast<size_t>(g) + static_cast<size_t>(j)] >>
                            shift;
                        fw.write_bits(static_cast<uint32_t>(raw) & mask, x);
                    }
                }
            }

            // Filter residuals
            Encoder::write_residues(f.filter_residuals.data(), static_cast<int>(f.filter_residuals.size()), uval, fw);
        } else {
            fw.write_bit(0); // no filter for this subframe
            Encoder::write_residues(subframe_data, subframe_size, uval, fw);
        }
    }

    // ============================================================================
    // Encoder: write one channel
    // ============================================================================

    void encode_channel(const int32_t *samples, int nb_samples, int bps, int sample_shift, int lpc_mode,
                        int sample_rate, const EncoderConfig &cfg, BitStreamWriter &fw) {
        int const subframe_size = nb_samples - 1;
        const int32_t *subframe_data = samples + 1;

        // The residual-partition window must match the decoder exactly:
        // uval = base_align << shift, with shift chosen from the sample rate.
        int const residue_shift = sample_rate < 11025 ? 3 : (sample_rate < 22050 ? 2 : (sample_rate < 44100 ? 1 : 0));
        int const base_align = (((sample_rate + 511) >> 9) + 3) & ~3;
        int const uval = base_align << residue_shift;
        // Split positions are coded as 6-bit multiples of subframe_scale.
        int const subframe_scale = base_align << 1;

        // Cache subframe evaluations keyed by (offset, len, prev_len_capped).
        // Capping prev_len at 256 (max filter order) maximizes cache hits across
        // candidate partitions that share suffixes with different earlier splits.
        struct CacheEntry {
            int offset;
            int len;
            int prev_cap;
            SubframeChoice choice;
        };
        std::vector<CacheEntry> analyses;
        analyses.reserve(48);
        auto analyse = [&](int offset, int len, int prev_len) -> const SubframeChoice & {
            int const prev_cap = std::min(prev_len, 256);
            for (auto const &a : analyses) {
                if (a.offset == offset && a.len == len && a.prev_cap == prev_cap) return a.choice;
            }
            analyses.push_back(
                {offset, len, prev_cap, evaluate_subframe(subframe_data + offset, len, prev_len, uval, cfg)});
            return analyses.back().choice;
        };

        int best_cost = INT_MAX;
        int best_splits = 0;
        std::vector<SubframeChoice> best_choices;
        std::vector<int> best_lens;
        std::vector<int> best_vs;
        std::vector<std::vector<int>> tried_cuts;

        // Price every candidate partition by its exact bit cost (including split
        // points and exact subframe + residue encoding).
        auto consider = [&](const std::vector<int> &cuts) {
            int const n = static_cast<int>(cuts.size()) + 1;
            if (n < 1 || n > kMaxSubframes) return;

            std::vector<int> lens;
            std::vector<int> vs;
            lens.reserve(static_cast<size_t>(n));
            vs.reserve(cuts.size());
            int off = 0;
            int prev_v = 0;
            for (int i = 0; i < n; i++) {
                int const end = (i + 1 < n) ? cuts[static_cast<size_t>(i)] : subframe_size;
                if (i + 1 < n) {
                    if (end <= 0 || end > subframe_size - subframe_scale || (end % subframe_scale) != 0) return;
                    int const v = end / subframe_scale;
                    if (v <= prev_v || v > 63) return;
                    vs.push_back(v);
                    prev_v = v;
                }
                int const len = end - off;
                if (len <= 0) return;
                lens.push_back(len);
                off = end;
            }

            // Skip duplicate partitions.
            for (auto const &prev : tried_cuts) {
                if (prev == vs) return;
            }
            tried_cuts.push_back(vs);

            int cost = (n - 1) * kSplitPointBits;
            int prev_len = 0;
            off = 0;
            for (int i = 0; i < n; i++) {
                cost += analyse(off, lens[static_cast<size_t>(i)], prev_len).total_bits;
                off += lens[static_cast<size_t>(i)];
                prev_len = lens[static_cast<size_t>(i)];
            }
            if (cost >= best_cost) return;

            best_cost = cost;
            best_splits = n;
            best_lens = std::move(lens);
            best_vs = std::move(vs);
            best_choices.clear();
            best_choices.reserve(static_cast<size_t>(n));
            prev_len = 0;
            off = 0;
            for (int i = 0; i < n; i++) {
                best_choices.push_back(analyse(off, best_lens[static_cast<size_t>(i)], prev_len));
                off += best_lens[static_cast<size_t>(i)];
                prev_len = best_lens[static_cast<size_t>(i)];
            }
        };

        consider({}); // one subframe

        if (cfg.test_subframe_splits && subframe_size >= 2 * subframe_scale) {
            auto add_uniform = [&](int n) {
                std::vector<int> cuts;
                cuts.reserve(static_cast<size_t>(n - 1));
                for (int i = 1; i < n; i++) {
                    cuts.push_back((subframe_size * i / n) / subframe_scale * subframe_scale);
                }
                consider(cuts);
            };

            // Short warmup-prefix splits: a tiny 1-unit (or 2-unit) first subframe
            // lets the subsequent high-order subframes reuse its tail as filter
            // warmup at zero warmup bit cost. Interior cuts align with add_uniform
            // so tail subframes hit the subframe evaluation cache directly.
            auto add_prefix_uniform = [&](int prefix_units, int rest_parts) {
                int const p = prefix_units * subframe_scale;
                if (p <= 0 || p >= subframe_size) return;
                std::vector<int> cuts;
                cuts.push_back(p);
                for (int i = 1; i < rest_parts; i++) {
                    int const c = ((subframe_size * i / rest_parts) / subframe_scale) * subframe_scale;
                    if (c > p) cuts.push_back(c);
                }
                consider(cuts);
            };

            if (cfg.fast_split_screen) {
                add_uniform(2);
                add_prefix_uniform(1, 1);
            } else if (!cfg.deep_polish) {
                // Fast finalist-ranking split set: keeps ranking accurate across
                // candidate (lpc_mode, decorr) pairs without multiplying all
                // exhaustive partitions and cut-slides across losing modes.
                int const max_order = predictor_sizes[static_cast<size_t>(std::min(cfg.max_filter_order_idx, 14))];
                auto dp_plans = plan_spectral_dp(subframe_data, subframe_size, subframe_scale, max_order, 5);
                add_uniform(2);
                if (best_choices[0].use_filter || !dp_plans.empty()) {
                    add_uniform(4);
                    add_prefix_uniform(1, 1);
                    add_prefix_uniform(1, 2);
                    if (!dp_plans.empty()) consider(dp_plans[0]);
                }
            } else {
                int const max_order = predictor_sizes[static_cast<size_t>(std::min(cfg.max_filter_order_idx, 14))];
                bool const need_prefix2 = (max_order > subframe_scale);

                // Run exact global Spectral-MDL DP first (~0.5 ms) so uniform white noise
                // and near-exact stationary tones avoid testing dozens of redundant grids.
                int const max_spec_segs = (cfg.preset == 0) ? 4 : ((cfg.preset == 1) ? 5 : ((cfg.preset == 2) ? 6 : 8));
                auto dp_plans =
                    plan_spectral_dp(subframe_data, subframe_size, subframe_scale, max_order, max_spec_segs);

                bool const whole_unfiltered = !best_choices[0].use_filter;
                bool const whole_near_exact_stationary =
                    best_choices[0].use_filter && best_choices[0].filter.filter_order <= 16 &&
                    best_choices[0].total_bits < subframe_size * 2 && dp_plans.empty();

                if (whole_unfiltered && dp_plans.empty()) {
                    // Uniform noise: only check 2-way split and raw amplitude DP (catches
                    // sudden silence/level jumps without wasting 40+ subframe evaluations).
                    add_uniform(2);
                    SplitPlan const raw_plan = plan_subframe_splits(subframe_data, subframe_size, subframe_scale);
                    if (!raw_plan.splits.empty()) consider(raw_plan.splits);
                } else if (whole_near_exact_stationary) {
                    // Near-exact stationary low-order signal (e.g. pure tones): check halving
                    // and warmup-prefix reuse without running blind 3..8 grids.
                    add_uniform(2);
                    add_prefix_uniform(1, 1);
                    add_prefix_uniform(1, 2);
                } else {
                    if (cfg.preset == 0) {
                        add_uniform(2);
                        add_prefix_uniform(1, 1);
                        if (cfg.eval_level >= 1) {
                            add_uniform(4);
                            add_prefix_uniform(1, 2);
                        }
                    } else if (cfg.preset == 1) {
                        add_uniform(2);
                        add_uniform(4);
                        add_prefix_uniform(1, 1);
                        add_prefix_uniform(1, 2);
                        if (cfg.eval_level >= 1) {
                            add_uniform(3);
                            add_prefix_uniform(1, 3);
                        }
                    } else if (cfg.preset == 2) {
                        add_uniform(2);
                        add_uniform(3);
                        add_uniform(4);
                        add_prefix_uniform(1, 1);
                        add_prefix_uniform(1, 2);
                        add_prefix_uniform(1, 3);
                        if (cfg.eval_level >= 1) {
                            add_prefix_uniform(1, 4);
                            if (need_prefix2) add_prefix_uniform(2, 2);
                        }
                    } else {
                        for (int n : {2, 3, 4}) add_uniform(n);
                        add_prefix_uniform(1, 1);
                        add_prefix_uniform(1, 2);
                        add_prefix_uniform(1, 3);
                        if (cfg.max_compression) {
                            add_uniform(6);
                            add_uniform(8);
                            add_prefix_uniform(1, 4);
                        }
                        if (need_prefix2) {
                            add_prefix_uniform(2, 1);
                            add_prefix_uniform(2, 2);
                        }
                    }

                    // Evaluate global Spectral-MDL DP proposals (+ warmup-prefixed variants).
                    for (const auto &cuts : dp_plans) {
                        consider(cuts);
                        if (cfg.preset >= 2 && cuts[0] > subframe_scale && cuts.size() + 1 < kMaxSubframes) {
                            std::vector<int> with_prefix;
                            with_prefix.push_back(subframe_scale);
                            with_prefix.insert(with_prefix.end(), cuts.begin(), cuts.end());
                            consider(with_prefix);
                        }
                    }

                    // Filter-aware DP split proposal: run DP over fast order-16 LPC
                    // residuals so boundaries align with actual spectral/transient changes.
                    if (cfg.preset >= 2 || cfg.eval_level >= 1) {
                        std::vector<int32_t> guide;
                        compute_guide_residuals(subframe_data, subframe_size, guide);
                        SplitPlan const lpc_plan = plan_subframe_splits(guide.data(), subframe_size, subframe_scale);
                        if (!lpc_plan.splits.empty()) {
                            consider(lpc_plan.splits);
                            if (cfg.preset >= 3 && lpc_plan.splits[0] > subframe_scale &&
                                lpc_plan.splits.size() + 1 < kMaxSubframes) {
                                std::vector<int> with_prefix;
                                with_prefix.push_back(subframe_scale);
                                with_prefix.insert(with_prefix.end(), lpc_plan.splits.begin(), lpc_plan.splits.end());
                                consider(with_prefix);
                            }
                        }
                    }

                    // Raw-signal DP split proposal catches sudden amplitude/silence transitions at max eval.
                    if (cfg.eval_level >= 2) {
                        SplitPlan const raw_plan = plan_subframe_splits(subframe_data, subframe_size, subframe_scale);
                        if (!raw_plan.splits.empty()) consider(raw_plan.splits);
                    }

                    // Exact Cut-Position Local Refinement (coordinate descent on split boundaries):
                    // slides each cut +-1/2/4 units, tests merges, warmup prefix, and splitting
                    // the costliest subframe — run ONLY during deep_polish on the winning frame mode.
                    if (cfg.deep_polish && cfg.preset >= 2) {
                        int const max_cut_unit = std::min(63, (subframe_size - subframe_scale) / subframe_scale);
                        int const refine_rounds = (cfg.preset >= 4 && cfg.max_compression) ? 2 : 1;
                        for (int round = 0; round < refine_rounds; round++) {
                            int const start_cost = best_cost;

                            // 1) Try adding a 1-unit warmup prefix if not already present.
                            if (static_cast<int>(best_vs.size()) + 1 < kMaxSubframes &&
                                (best_vs.empty() || best_vs[0] > 1)) {
                                std::vector<int> trial;
                                trial.push_back(subframe_scale);
                                for (int v : best_vs) trial.push_back(v * subframe_scale);
                                consider(trial);
                            }

                            // 2) Try sliding each cut left/right and try deleting (merging) it.
                            std::vector<int> const cur_vs = best_vs;
                            for (size_t ci = 0; ci < cur_vs.size(); ci++) {
                                if (ci >= best_vs.size()) break;
                                int const v_orig = best_vs[ci];
                                int const lo_v = (ci == 0) ? 1 : (best_vs[ci - 1] + 1);
                                int const hi_v = (ci + 1 < best_vs.size()) ? (best_vs[ci + 1] - 1) : max_cut_unit;

                                // Try merging adjacent subframes by removing this cut.
                                {
                                    std::vector<int> merged;
                                    merged.reserve(best_vs.size() - 1);
                                    for (size_t j = 0; j < best_vs.size(); j++) {
                                        if (j != ci) merged.push_back(best_vs[j] * subframe_scale);
                                    }
                                    consider(merged);
                                }

                                if (ci >= best_vs.size()) break;
                                static constexpr int kDeltasP2[] = {-1, 1, -2, 2};
                                static constexpr int kDeltasP4[] = {-1, 1, -2, 2, -4, 4};
                                const int *deltas = (cfg.preset >= 4) ? kDeltasP4 : kDeltasP2;
                                int const n_deltas = (cfg.preset >= 4) ? 6 : 4;
                                for (int di = 0; di < n_deltas; di++) {
                                    int const cand_v = v_orig + deltas[di];
                                    if (cand_v < lo_v || cand_v > hi_v) continue;
                                    std::vector<int> shifted;
                                    shifted.reserve(best_vs.size());
                                    for (size_t j = 0; j < best_vs.size(); j++) {
                                        int const vj = (j == ci) ? cand_v : best_vs[j];
                                        shifted.push_back(vj * subframe_scale);
                                    }
                                    consider(shifted);
                                }
                            }

                            // 3) Try bisecting the highest-cost subframe if budget remains.
                            if (static_cast<int>(best_vs.size()) + 1 < kMaxSubframes && best_splits > 0) {
                                size_t worst_s = 0;
                                int worst_bits = -1;
                                int off_s = 0;
                                int worst_off = 0;
                                for (size_t s = 0; s < best_choices.size(); s++) {
                                    int const len_s = best_lens[s];
                                    if (len_s >= 2 * subframe_scale && best_choices[s].total_bits > worst_bits) {
                                        worst_bits = best_choices[s].total_bits;
                                        worst_s = s;
                                        worst_off = off_s;
                                    }
                                    off_s += len_s;
                                }
                                if (worst_bits > 0) {
                                    int const mid_v = (worst_off + best_lens[worst_s] / 2) / subframe_scale;
                                    int const prev_u = (worst_s == 0) ? 0 : best_vs[worst_s - 1];
                                    int const next_u =
                                        (worst_s < best_vs.size()) ? best_vs[worst_s] : (max_cut_unit + 1);
                                    if (mid_v > prev_u && mid_v < next_u && mid_v <= max_cut_unit) {
                                        std::vector<int> split_cuts;
                                        split_cuts.reserve(best_vs.size() + 1);
                                        for (size_t j = 0; j < best_vs.size(); j++) {
                                            if (j == worst_s) split_cuts.push_back(mid_v * subframe_scale);
                                            split_cuts.push_back(best_vs[j] * subframe_scale);
                                        }
                                        if (worst_s == best_vs.size()) split_cuts.push_back(mid_v * subframe_scale);
                                        consider(split_cuts);
                                    }
                                }
                            }

                            if (best_cost >= start_cost) break;
                        }
                    }
                }
            }
        }

        // Polish pass on the final winning subframes (2-6 subframes per channel):
        // runs all 7 estimators (including IRLS L1 Q-Burg, Q-Burg 6, Tukey, Hann),
        // followed by tap coordinate descent and RD 4-tap group-width clamping.
        if (cfg.deep_polish && !cfg.fast_split_screen && cfg.preset >= 1) {
            int off = 0;
            int prev_len = 0;
            for (int i = 0; i < best_splits; i++) {
                int const len = best_lens[static_cast<size_t>(i)];
                auto &ch = best_choices[static_cast<size_t>(i)];
                if (cfg.test_filters) {
                    FilterConfig upgraded;
                    if (find_best_filter(subframe_data + off, len, prev_len, uval, cfg, upgraded, true) &&
                        upgraded.total_bits < ch.total_bits) {
                        ch.use_filter = true;
                        ch.filter = std::move(upgraded);
                        ch.total_bits = ch.filter.total_bits;
                    }
                }
                if (ch.use_filter) {
                    refine_filter(subframe_data + off, len, prev_len, uval, cfg, ch.filter);
                    ch.total_bits = ch.filter.total_bits;
                }
                off += len;
                prev_len = len;
            }
        }

        // Write header
        if (sample_shift > 0) {
            fw.write_bit(1);
            fw.write_bits(static_cast<uint32_t>(sample_shift - 1), 4);
            fw.write_bits(static_cast<uint32_t>(samples[0]), bps - sample_shift);
        } else {
            fw.write_bit(0);
            fw.write_bits(static_cast<uint32_t>(samples[0]), bps);
        }
        fw.write_bits(static_cast<uint32_t>(lpc_mode), 2);
        fw.write_bits(static_cast<uint32_t>(best_splits - 1), 3); // nb_subframes - 1

        // Write split points
        if (best_splits > 1) {
            for (int v : best_vs) {
                fw.write_bits(static_cast<uint32_t>(v), 6);
            }
        }

        // Write subframes
        int prev_len = 0;
        int offset = 0;
        for (int i = 0; i < best_splits; i++) {
            write_subframe(best_choices[static_cast<size_t>(i)], subframe_data + offset,
                           best_lens[static_cast<size_t>(i)], prev_len, uval, fw);
            offset += best_lens[static_cast<size_t>(i)];
            prev_len = best_lens[static_cast<size_t>(i)];
        }
    }
} // namespace takenc
