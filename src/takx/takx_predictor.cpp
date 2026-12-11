// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx_predictor_internal.hpp"
#include <atomic>

namespace takx::detail {

    namespace {
        std::atomic<OracleFrameCallback> g_oracle_cb{nullptr};
        std::atomic<void *> g_oracle_ctx{nullptr};
    } // namespace

    void set_oracle_observer(OracleFrameCallback cb, void *ctx) noexcept {
        g_oracle_ctx.store(ctx, std::memory_order_release);
        g_oracle_cb.store(cb, std::memory_order_release);
    }

    bool is_oracle_observer_active() noexcept {
        return g_oracle_cb.load(std::memory_order_acquire) != nullptr;
    }

    void notify_oracle_frame(uint64_t frame_idx, uint64_t start_sample, int n_samples,
                             const std::vector<std::vector<int64_t>> &raw_planar, const OracleFrameData &oracle) {
        OracleFrameCallback const cb = g_oracle_cb.load(std::memory_order_acquire);
        if (cb != nullptr) {
            cb(g_oracle_ctx.load(std::memory_order_acquire), frame_idx, start_sample, n_samples, raw_planar, oracle);
        }
    }

    namespace {
        std::vector<uint8_t> encode_int_frame_impl(const std::vector<std::vector<int64_t>> &planar, int n_samples,
                                                   const TakxConfig &cfg, FrameStats *stats_out,
                                                   OracleFrameData *oracle_out) {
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
            uint8_t const common_wb =
                (global_or == 0ULL) ? 0u : static_cast<uint8_t>(std::min<int>(31, std::countr_zero(global_or)));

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

                int const per_fd_keep =
                    (preset == 0) ? 1 : ((preset == 1) ? 2 : ((preset <= 3) ? 3 : (cfg.max_compression ? 4 : 3)));
                int const max_per_mode = (preset >= 4 && cfg.max_compression) ? 2 : 1;

                std::vector<StereoCand> top_cands;
                double best_fd0_base = std::numeric_limits<double>::infinity();
                double best_fd1_base = std::numeric_limits<double>::infinity();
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
                    for (int i = 0; i < n_samples; ++i)
                        diff_rl[static_cast<size_t>(i)] = R[static_cast<size_t>(i)] - L[static_cast<size_t>(i)];
                    double const c_rl = quick_channel_cost(diff_rl.data(), n_samples);
                    cands.push_back({cL + c_rl, 0u, fd, 1u, {}, {L, diff_rl}, 0.0, false});

                    // Mode 2: L - R, R
                    std::vector<int64_t> diff_lr(static_cast<size_t>(n_samples));
                    for (int i = 0; i < n_samples; ++i)
                        diff_lr[static_cast<size_t>(i)] = L[static_cast<size_t>(i)] - R[static_cast<size_t>(i)];
                    double const c_lr = quick_channel_cost(diff_lr.data(), n_samples);
                    cands.push_back({c_lr + cR, 0u, fd, 2u, {}, {diff_lr, R}, 0.0, false});

                    // Mode 3: Standard M-S Lifting (S = L - R, M = R + (S >> 1))
                    std::vector<int64_t> M(static_cast<size_t>(n_samples));
                    for (int i = 0; i < n_samples; ++i)
                        M[static_cast<size_t>(i)] = R[static_cast<size_t>(i)] + (diff_lr[static_cast<size_t>(i)] >> 1);
                    double const cM = quick_channel_cost(M.data(), n_samples);
                    cands.push_back({cM + c_lr, 0u, fd, 3u, {}, {M, diff_lr}, 0.0, false});

                    double const fd_base = std::min({cL + cR, cL + c_rl, c_lr + cR, cM + c_lr});
                    if (fd == 0u) {
                        best_fd0_base = fd_base;
                    } else if (fd == 1u) {
                        best_fd1_base = fd_base;
                        double const tol = (preset >= 3) ? 1.07 : 1.035;
                        if (fd_base > best_fd0_base * tol) continue;
                    } else if (fd == 2u) {
                        double const tol = (preset >= 4 && cfg.max_compression) ? 1.04 : 1.005;
                        if (best_fd1_base > best_fd0_base * 1.02 || fd_base > best_fd1_base * tol) continue;
                    }

                    // Modes 4, 5, 6, and 7 (Q13 Delay-FIR up to 31 taps, 3-step lifting, and piecewise M-S+FIR).
                    if (preset >= 1 && (cfg.max_decode_taps == 0 || cfg.max_decode_taps >= 6)) {
                        int const max_d = (preset >= 3) ? kMaxDecorrDelay : ((preset == 2) ? 8 : 4);
                        std::vector<int> tap_list;
                        if (preset == 1)
                            tap_list = {1, 5};
                        else if (preset == 2)
                            tap_list = {1, 5, 9, 15};
                        else if (preset == 3)
                            tap_list = {1, 5, 9, 15, 23};
                        else
                            tap_list = {1, 5, 9, 15, 23, 31};
                        std::vector<std::vector<int64_t>> ms_pair = {M, diff_lr};

                        // Hoist Burg-10 whitening ONCE per direction instead of repeating for every tap count.
                        WhitenedPair wp_dir[2], wp_ms[2];
                        if (n_samples >= 64) {
                            prewhiten_stereo_pair(fd_work[0], fd_work[1], wp_dir[0]);
                            prewhiten_stereo_pair(fd_work[1], fd_work[0], wp_dir[1]);
                            prewhiten_stereo_pair(ms_pair[0], ms_pair[1], wp_ms[0]);
                            prewhiten_stereo_pair(ms_pair[1], ms_pair[0], wp_ms[1]);
                        }

                        for (int fir_taps : tap_list) {
                            if (cfg.max_decode_taps > 0 && fir_taps > cfg.max_decode_taps / 2) continue;
                            int const eff_d = (fir_taps == 1) ? std::min(max_d, 2) : max_d;
                            double const fir_pen =
                                static_cast<double>(32 + fir_taps * 16) + std::max(0.0, cfg.decode_complexity_lambda) *
                                                                              static_cast<double>(fir_taps) *
                                                                              (static_cast<double>(n_samples) / 1024.0);

                            // Mode 4: Direct L->R or R->L FIR
                            for (int dir = 0; dir < 2; ++dir) {
                                uint8_t const p = static_cast<uint8_t>(dir);
                                uint8_t const c = static_cast<uint8_t>(1 - dir);
                                DecorrEdge e;
                                e.parent = p;
                                e.child = c;
                                std::vector<int64_t> res_c;
                                if (fit_cross_channel_fir(fd_work[p], fd_work[c], eff_d, fir_taps, e, res_c, false,
                                                          n_samples >= 64 ? &wp_dir[dir] : nullptr)) {
                                    double const c_res = quick_channel_cost(res_c.data(), n_samples);
                                    std::vector<std::vector<int64_t>> w = fd_work;
                                    w[c] = std::move(res_c);
                                    cands.push_back({(p == 0 ? cL : cR) + c_res + fir_pen,
                                                     0u,
                                                     fd,
                                                     4u,
                                                     {e},
                                                     std::move(w),
                                                     static_cast<double>(fir_taps) / 2.0,
                                                     true});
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
                                if (fit_cross_channel_fir(ms_pair[p], ms_pair[c], eff_d, fir_taps, e, res_c, false,
                                                          n_samples >= 64 ? &wp_ms[dir] : nullptr)) {
                                    double const c_res = quick_channel_cost(res_c.data(), n_samples);
                                    std::vector<std::vector<int64_t>> w = ms_pair;
                                    w[c] = std::move(res_c);
                                    cands.push_back({(p == 0 ? cM : c_lr) + c_res + fir_pen,
                                                     0u,
                                                     fd,
                                                     5u,
                                                     {e},
                                                     std::move(w),
                                                     static_cast<double>(fir_taps) / 2.0,
                                                     true});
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
                                if (!fit_cross_channel_fir(R, L, md, t1, e1, S1, false,
                                                           n_samples >= 64 ? &wp_dir[1] : nullptr))
                                    return;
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
                                    S3 = std::move(S1);
                                }
                                double const tot_taps = static_cast<double>(t1 + t2 + e3.n_taps);
                                double const pen3 = 96.0 + tot_taps * 16.0 +
                                                    std::max(0.0, cfg.decode_complexity_lambda) * (tot_taps / 2.0) *
                                                        (static_cast<double>(n_samples) / 1024.0);
                                double const c_m2 = quick_channel_cost(M2.data(), n_samples);
                                double const c_s3 = quick_channel_cost(S3.data(), n_samples);
                                cands.push_back({c_m2 + c_s3 + pen3,
                                                 0u,
                                                 fd,
                                                 6u,
                                                 {e1, e2, e3},
                                                 {std::move(M2), std::move(S3)},
                                                 tot_taps / 2.0,
                                                 true});
                            };
                            try_lifting(1, 1, 1, 1);
                            int const t_wide = (preset >= 4) ? 15 : ((preset == 3) ? 9 : 5);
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
                                        if (!fit_cross_channel_fir(sub_M, sub_S, bd, btaps, eb, dummy_res, false))
                                            continue;
                                        std::vector<int64_t> seg(static_cast<size_t>(sl));
                                        int const hw = btaps / 2;
                                        int const d = static_cast<int>(eb.delay);
                                        bool safe = true;
                                        for (int i = s0; i < s1; ++i) {
                                            int64_t sum = 4096LL;
                                            for (int t = 0; t < btaps; ++t) {
                                                int const idx = i - d + (t - hw);
                                                if (idx >= 0 && idx < n_samples) {
                                                    sum += static_cast<int64_t>(eb.taps[static_cast<size_t>(t)]) *
                                                           M[static_cast<size_t>(idx)];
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
                                                               (static_cast<double>(btaps) / 2.0) *
                                                               (static_cast<double>(sl) / 1024.0);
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
                                        std::memcpy(S_pw.data() + s0, best_seg.data(),
                                                    static_cast<size_t>(sl) * sizeof(int64_t));
                                        pw_macs += (static_cast<double>(best_eb.n_taps) * static_cast<double>(sl)) /
                                                   (2.0 * static_cast<double>(n_samples));
                                    }
                                }
                                if (any_pw) {
                                    double const c_spw = quick_channel_cost(S_pw.data(), n_samples);
                                    cands.push_back({cM + c_spw + pw_hdr_bits,
                                                     0u,
                                                     fd,
                                                     7u,
                                                     std::move(pw_edges),
                                                     {M, std::move(S_pw)},
                                                     pw_macs,
                                                     true});
                                }
                            }
                        }
                    }

                    std::stable_sort(cands.begin(), cands.end(),
                                     [](const StereoCand &a, const StereoCand &b) { return a.est_cost < b.est_cost; });

                    // Guarantee stereo mode-family diversity: never let multi-tap FIR estimates
                    // crowd out the best simple 0-FIR mode (e.g. Mode 3 M-S) or 1-tap Givens/delay mode.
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
                            if (cands[idx].decorr_type <= 3u) {
                                take_idx(idx);
                                break;
                            }
                        }
                        for (size_t idx = 0; idx < cands.size(); ++idx) {
                            if (!taken[idx] && cands[idx].decorr_type >= 4u && cands[idx].decorr_type <= 6u) {
                                bool all_1tap = !cands[idx].edges.empty();
                                for (const auto &e : cands[idx].edges)
                                    if (e.n_taps > 1u) all_1tap = false;
                                if (all_1tap) {
                                    take_idx(idx);
                                    break;
                                }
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
                        (void)encode_candidate_topology(common_wb, sc.frame_diff, sc.decorr_type, sc.edges, sc.work,
                                                        n_samples, cfg, sc.decorr_macs, sc.used_fir, dummy_st,
                                                        &sc.screen_bytes);
                    }
                    std::stable_sort(top_cands.begin(), top_cands.end(), [](const StereoCand &a, const StereoCand &b) {
                        return a.screen_bytes < b.screen_bytes;
                    });
                }

                int const n_finalists = (preset <= 1) ? 1 : ((preset == 2) ? (cfg.extra_search ? 2 : 1) : 2);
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
                                top_cands[i].screen_bytes <=
                                    top_cands[0].screen_bytes + (top_cands[0].screen_bytes / 100u) + 32u) {
                                final_indices.push_back(i);
                                break;
                            }
                        }
                    }
                }

                std::vector<uint8_t> best_bytes;
                FrameStats best_stats{};
                OracleFrameData best_oracle{};
                for (size_t idx : final_indices) {
                    auto &sc = top_cands[idx];
                    FrameStats st{};
                    OracleFrameData cand_oracle{};
                    std::vector<uint8_t> cand_bytes = encode_candidate_topology(
                        common_wb, sc.frame_diff, sc.decorr_type, sc.edges, std::move(sc.work), n_samples, cfg,
                        sc.decorr_macs, sc.used_fir, st, nullptr, oracle_out != nullptr ? &cand_oracle : nullptr);
                    if (best_bytes.empty() || cand_bytes.size() < best_bytes.size()) {
                        best_bytes = std::move(cand_bytes);
                        best_stats = st;
                        if (oracle_out != nullptr) best_oracle = std::move(cand_oracle);
                    }
                }
                if (stats_out != nullptr) *stats_out = best_stats;
                if (oracle_out != nullptr) *oracle_out = std::move(best_oracle);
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
                        base_cost[static_cast<size_t>(ch)] =
                            quick_channel_cost(out_c.work[static_cast<size_t>(ch)].data(), n_samples);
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
                                diff[static_cast<size_t>(i)] =
                                    out_c.work[static_cast<size_t>(v)][static_cast<size_t>(i)] -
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
                                if (fit_cross_channel_fir(out_c.work[static_cast<size_t>(u)],
                                                          out_c.work[static_cast<size_t>(v)], max_d, fir_taps, fe, fres,
                                                          false)) {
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

                    std::stable_sort(candidates.begin(), candidates.end(),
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
                        std::stable_sort(
                            chosen_edges.begin(), chosen_edges.end(),
                            [&](const DecorrEdge &a, const DecorrEdge &b) { return depth[a.child] < depth[b.child]; });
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
                    (void)encode_candidate_topology(common_wb, nc.frame_diff, nc.decorr_type, nc.forest_edges, nc.work,
                                                    n_samples, cfg, nc.decorr_macs, nc.used_delay_fir, dummy_st,
                                                    &nc.screen_bytes);
                }
                std::stable_sort(nd_cands.begin(), nd_cands.end(),
                                 [](const NdCand &a, const NdCand &b) { return a.screen_bytes < b.screen_bytes; });
            }

            int const nd_eval =
                (preset >= 4 && cfg.max_compression) ? std::min<int>(2, static_cast<int>(nd_cands.size())) : 1;
            std::vector<uint8_t> best_bytes;
            FrameStats best_stats{};
            OracleFrameData best_oracle{};
            for (int i = 0; i < nd_eval; ++i) {
                auto &nc = nd_cands[static_cast<size_t>(i)];
                FrameStats st{};
                OracleFrameData cand_oracle{};
                auto cb = encode_candidate_topology(
                    common_wb, nc.frame_diff, nc.decorr_type, nc.forest_edges, std::move(nc.work), n_samples, cfg,
                    nc.decorr_macs, nc.used_delay_fir, st, nullptr, oracle_out != nullptr ? &cand_oracle : nullptr);
                if (best_bytes.empty() || cb.size() < best_bytes.size()) {
                    best_bytes = std::move(cb);
                    best_stats = st;
                    if (oracle_out != nullptr) best_oracle = std::move(cand_oracle);
                }
            }
            if (stats_out != nullptr) *stats_out = best_stats;
            if (oracle_out != nullptr) *oracle_out = std::move(best_oracle);
            return best_bytes;
        }
    } // namespace

    std::vector<uint8_t> encode_int_frame(const std::vector<std::vector<int64_t>> &planar, int n_samples,
                                          const TakxConfig &cfg, FrameStats *stats_out) {
        return encode_int_frame_impl(planar, n_samples, cfg, stats_out, nullptr);
    }

    std::vector<uint8_t> encode_int_frame_oracle(const std::vector<std::vector<int64_t>> &planar, int n_samples,
                                                 const TakxConfig &cfg, FrameStats *stats_out,
                                                 OracleFrameData *oracle_out) {
        return encode_int_frame_impl(planar, n_samples, cfg, stats_out, oracle_out);
    }

    void decode_int_frame(std::span<const uint8_t> payload, int channels, int n_samples,
                          std::vector<std::vector<int64_t>> &planar_out) {
        if (channels <= 0 || channels > 32 || n_samples <= 0) {
            throw std::runtime_error("TAK-X invalid decode frame dimensions");
        }
        ByteReader r(payload);
        if (!r.has(3u)) throw std::runtime_error("TAK-X truncated frame header");

        uint8_t const hdr0 = r.read_u8("TAK-X truncated frame header");
        if ((hdr0 & 0x80u) != 0u) throw std::runtime_error("TAK-X invalid frame header reserved bit");
        uint8_t const common_wb = hdr0 & 0x1Fu;
        uint8_t const frame_diff = (hdr0 >> 5) & 0x03u;
        if (frame_diff > 2u) throw std::runtime_error("TAK-X invalid frame_diff order");
        uint8_t const decorr_type = r.read_u8("TAK-X truncated frame header");
        if (decorr_type > 7u) throw std::runtime_error("TAK-X unknown decorrelation type");
        if (channels != 2 && (decorr_type == 1u || decorr_type == 2u || decorr_type == 3u || decorr_type == 5u ||
                              decorr_type == 6u || decorr_type == 7u)) {
            throw std::runtime_error("TAK-X stereo decorrelation on non-stereo stream");
        }

        auto read_edge = [&](DecorrEdge &e) {
            if (!r.has(4u)) throw std::runtime_error("TAK-X truncated decorrelation edge");
            e.parent = r.read_u8("TAK-X truncated decorrelation edge");
            e.child = r.read_u8("TAK-X truncated decorrelation edge");
            e.delay = r.read_i8("TAK-X truncated decorrelation edge");
            e.n_taps = r.read_u8("TAK-X truncated decorrelation edge");
            if (e.parent >= channels || e.child >= channels || e.parent == e.child) {
                throw std::runtime_error("TAK-X invalid decorrelation edge topology");
            }
            if (e.delay < -kMaxDecorrDelay || e.delay > kMaxDecorrDelay) {
                throw std::runtime_error("TAK-X invalid decorrelation delay");
            }
            if (e.n_taps != 0 && e.n_taps != 1 && e.n_taps != 3 && e.n_taps != 5 && e.n_taps != 9 && e.n_taps != 15 &&
                e.n_taps != 23 && e.n_taps != 31) {
                throw std::runtime_error("TAK-X invalid decorrelation tap count");
            }
            if (!r.has(static_cast<size_t>(e.n_taps) * 2u)) {
                throw std::runtime_error("TAK-X truncated decorrelation taps");
            }
            for (int t = 0; t < static_cast<int>(e.n_taps); ++t) {
                e.taps[static_cast<size_t>(t)] = r.read_i16_le("TAK-X truncated decorrelation taps");
            }
        };

        std::vector<DecorrEdge> forest_edges;
        if (decorr_type == 4u || decorr_type == 5u || decorr_type == 6u || decorr_type == 7u) {
            int const n_edges = static_cast<int>(r.read_u8("TAK-X truncated edge count"));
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

        uint8_t const post_fir_flag = r.read_u8("TAK-X truncated post-FIR flag");
        if (post_fir_flag > 1u) throw std::runtime_error("TAK-X invalid post-FIR flag");
        DecorrEdge post_edge;
        if (post_fir_flag == 1u) {
            read_edge(post_edge);
        }

        std::vector<int> ch_order, parent_of;
        compute_channel_topology(channels, decorr_type, forest_edges, ch_order, parent_of);

        // Verify topological order validity against crafted forest ordering.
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
            bool ext_v21 = false;
            RangeClamp range_clamp{};
            std::vector<HuberNlmsStage> huber_stages;
            std::vector<int> sf_lens;
            std::vector<DecodedSubframeParams> sf_params;
        };
        std::vector<DecodedChannelMeta> ch_meta(static_cast<size_t>(channels));

        planar_out.resize(static_cast<size_t>(channels));
        for (int ch = 0; ch < channels; ++ch) {
            planar_out[static_cast<size_t>(ch)].resize(static_cast<size_t>(n_samples));
        }

        // Decode entropy streams in topological order so parent final_residuals are ready for child channels.
        for (int ch : ch_order) {
            auto &dst = planar_out[static_cast<size_t>(ch)];
            auto &cm = ch_meta[static_cast<size_t>(ch)];

            uint8_t const ch_hdr = r.read_u8("TAK-X truncated channel header");
            if ((ch_hdr & 0x01u) != 0u) {
                cm.all_zero = true;
                std::memset(dst.data(), 0, static_cast<size_t>(n_samples) * sizeof(int64_t));
                continue;
            }
            cm.extra_wb = (ch_hdr >> 1) & 0x1Fu;
            cm.pre_diff = (ch_hdr & 0x40u) != 0u;
            bool const multi = (ch_hdr & 0x80u) != 0u;

            uint8_t const nlms_hdr = r.read_u8("TAK-X truncated NLMS header");
            if ((nlms_hdr & 0x80u) == 0u) {
                // Legacy TAK-X v2 64-tap NLMS header (decode-only; exact 64-bit energy sum per TAKX_FORMAT.md §3.5).
                cm.ext_v21 = false;
                cm.nlms_mode = nlms_hdr & 0x03u;
                cm.nlms_shift = (nlms_hdr >> 2) & 0x1Fu;
                if (cm.nlms_shift > 24u) throw std::runtime_error("TAK-X invalid NLMS shift");
            } else {
                // Extended TAK-X v2.1 header: Cascaded Huber-NLMS (0..4 stages) + optional RangeClamp.
                cm.ext_v21 = true;
                if ((nlms_hdr & 0x70u) != 0u) throw std::runtime_error("TAK-X invalid extended channel reserved bits");
                int const n_stages = static_cast<int>(nlms_hdr & 0x07u);
                if (n_stages > kMaxHuberStages) throw std::runtime_error("TAK-X invalid Huber-NLMS stage count");
                bool const has_clamp = (nlms_hdr & 0x08u) != 0u;
                if (!r.has(static_cast<size_t>(n_stages) * 3u)) {
                    throw std::runtime_error("TAK-X truncated Huber-NLMS stage headers");
                }
                cm.huber_stages.resize(static_cast<size_t>(n_stages));
                for (int s = 0; s < n_stages; ++s) {
                    auto sb = r.read_span(3u, "TAK-X truncated Huber-NLMS stage headers");
                    cm.huber_stages[static_cast<size_t>(s)] = parse_huber_stage(sb.data());
                }
                if (has_clamp) {
                    uint8_t const ctype = r.read_u8("TAK-X truncated RangeClamp type");
                    cm.range_clamp.active = true;
                    if (ctype == 0u) {
                        cm.range_clamp.lo = -32768LL;
                        cm.range_clamp.hi = 32767LL;
                    } else if (ctype == 1u) {
                        if (!r.has(4u)) throw std::runtime_error("TAK-X truncated RangeClamp i16");
                        cm.range_clamp.lo = static_cast<int64_t>(r.read_i16_le("TAK-X truncated RangeClamp i16"));
                        cm.range_clamp.hi = static_cast<int64_t>(r.read_i16_le("TAK-X truncated RangeClamp i16"));
                    } else if (ctype == 2u) {
                        if (!r.has(8u)) throw std::runtime_error("TAK-X truncated RangeClamp i32");
                        cm.range_clamp.lo = static_cast<int64_t>(r.read_i32_le("TAK-X truncated RangeClamp i32"));
                        cm.range_clamp.hi = static_cast<int64_t>(r.read_i32_le("TAK-X truncated RangeClamp i32"));
                    } else {
                        throw std::runtime_error("TAK-X invalid RangeClamp type");
                    }
                    if (cm.range_clamp.lo > cm.range_clamp.hi) {
                        throw std::runtime_error("TAK-X invalid RangeClamp bounds");
                    }
                }
            }

            if (!multi) {
                cm.sf_lens = {n_samples};
            } else {
                int const n_sf = static_cast<int>(r.read_u8("TAK-X truncated subframe count"));
                if (n_sf < 2 || n_sf > kMaxSubframes) throw std::runtime_error("TAK-X invalid subframe count");
                if (!r.has(static_cast<size_t>(n_sf - 1) * 2u)) {
                    throw std::runtime_error("TAK-X truncated subframe lengths");
                }
                int sum = 0;
                cm.sf_lens.resize(static_cast<size_t>(n_sf));
                for (int i = 0; i < n_sf - 1; ++i) {
                    int const sl = static_cast<int>(r.read_u16_le("TAK-X truncated subframe lengths"));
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
                size_t const next_off = parse_subframe_params(payload, r.pos(), pos, cm.sf_lens[sf], cm.sf_params[sf]);
                r.seek(next_off, "TAK-X truncated subframe parameters");
                pos += cm.sf_lens[sf];
            }

            uint32_t const res_len = r.read_u32_le("TAK-X truncated channel residual length");
            auto res_span = r.read_span(static_cast<size_t>(res_len), "TAK-X truncated channel residual payload");

            int const p_ch = parent_of[static_cast<size_t>(ch)];
            const int64_t *par_final = (p_ch >= 0 && !ch_meta[static_cast<size_t>(p_ch)].all_zero)
                                           ? planar_out[static_cast<size_t>(p_ch)].data()
                                           : nullptr;
            rans::decode_residuals(res_span, dst.data(), n_samples, par_final);

            for (int i = 0; i < n_samples; ++i) {
                if (exceeds_safety_limit(dst[static_cast<size_t>(i)], kSampleSafetyLimit)) {
                    throw std::runtime_error("TAK-X decoded residual overflow");
                }
            }
        }

        // Invert Stage 4 (NLMS / Cascaded Huber-NLMS) in topological order so parent's lpc_residuals feed child.
        thread_local std::vector<int64_t> tl_nlms_inv_buf;
        for (int ch : ch_order) {
            const auto &cm = ch_meta[static_cast<size_t>(ch)];
            if (cm.all_zero) continue;
            int const p_ch = parent_of[static_cast<size_t>(ch)];
            const int64_t *par_lpc = (p_ch >= 0 && !ch_meta[static_cast<size_t>(p_ch)].all_zero)
                                         ? planar_out[static_cast<size_t>(p_ch)].data()
                                         : nullptr;

            if (!cm.ext_v21) {
                if (cm.nlms_mode == 0u) continue;
                if (cm.nlms_mode == 3u && par_lpc == nullptr) {
                    throw std::runtime_error("TAK-X cross-channel NLMS missing parent channel");
                }
                if (tl_nlms_inv_buf.size() < static_cast<size_t>(n_samples)) {
                    tl_nlms_inv_buf.resize(static_cast<size_t>(n_samples));
                }
                run_nlms_decode(planar_out[static_cast<size_t>(ch)].data(), tl_nlms_inv_buf.data(), n_samples,
                                cm.nlms_mode, static_cast<int>(cm.nlms_shift), par_lpc);
                std::memcpy(planar_out[static_cast<size_t>(ch)].data(), tl_nlms_inv_buf.data(),
                            static_cast<size_t>(n_samples) * sizeof(int64_t));
            } else if (!cm.huber_stages.empty()) {
                int64_t *ch_ptr = planar_out[static_cast<size_t>(ch)].data();
                for (int s = static_cast<int>(cm.huber_stages.size()) - 1; s >= 0; --s) {
                    const auto &st = cm.huber_stages[static_cast<size_t>(s)];
                    if (kHuberIsCross[st.tap_code & 7u] && par_lpc == nullptr) {
                        throw std::runtime_error("TAK-X cross-channel Huber-NLMS missing parent channel");
                    }
                    run_huber_nlms(false, ch_ptr, ch_ptr, n_samples, st, par_lpc);
                }
            }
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
                invert_subframe_predictor(dst.data(), pos, cm.sf_lens[sf], cm.sf_params[sf], cm.range_clamp);
                pos += cm.sf_lens[sf];
            }

            if (cm.pre_diff) {
                for (int i = 1; i < n_samples; ++i) {
                    int64_t const v = dst[static_cast<size_t>(i - 1)] + dst[static_cast<size_t>(i)];
                    if (exceeds_safety_limit(v, kSampleSafetyLimit))
                        throw std::runtime_error("TAK-X pre-diff prefix sum overflow");
                    dst[static_cast<size_t>(i)] = v;
                }
            }

            if (cm.extra_wb > 0) {
                int64_t const wb_lim = kSampleSafetyLimit >> cm.extra_wb;
                for (int i = 0; i < n_samples; ++i) {
                    int64_t const v = dst[static_cast<size_t>(i)];
                    if (exceeds_safety_limit(v, wb_lim)) {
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
                if (exceeds_safety_limit(v, kSampleSafetyLimit))
                    throw std::runtime_error("TAK-X stereo decorr overflow");
                planar_out[1][static_cast<size_t>(i)] = v;
            }
        } else if (decorr_type == 2u) {
            for (int i = 0; i < n_samples; ++i) {
                int64_t const v = planar_out[0][static_cast<size_t>(i)] + planar_out[1][static_cast<size_t>(i)];
                if (exceeds_safety_limit(v, kSampleSafetyLimit))
                    throw std::runtime_error("TAK-X stereo decorr overflow");
                planar_out[0][static_cast<size_t>(i)] = v;
            }
        } else if (decorr_type == 3u) {
            for (int i = 0; i < n_samples; ++i) {
                int64_t const M = planar_out[0][static_cast<size_t>(i)];
                int64_t const S = planar_out[1][static_cast<size_t>(i)];
                int64_t const R = M - (S >> 1);
                int64_t const L = R + S;
                if (exceeds_safety_limit(L, kSampleSafetyLimit) || exceeds_safety_limit(R, kSampleSafetyLimit)) {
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
                if (exceeds_safety_limit(L, kSampleSafetyLimit) || exceeds_safety_limit(R, kSampleSafetyLimit)) {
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
            apply_edge_sub(S1, R, forest_edges[1]); // R  = M2 - U2(S1)
            std::vector<int64_t> L = std::move(S1);
            apply_edge_add(R, L, forest_edges[0]); // L  = S1 + P1(R)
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
                if (s0 < s1) {
                    apply_edge_fir_range<true>(Mv.data(), Sv.data(), n_samples, s0, s1, eb);
                }
            }
            for (int i = 0; i < n_samples; ++i) {
                int64_t const M = Mv[static_cast<size_t>(i)];
                int64_t const S = Sv[static_cast<size_t>(i)];
                int64_t const R = M - (S >> 1);
                int64_t const L = R + S;
                if (exceeds_safety_limit(L, kSampleSafetyLimit) || exceeds_safety_limit(R, kSampleSafetyLimit)) {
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
                    if (exceeds_safety_limit(v, kSampleSafetyLimit)) {
                        throw std::runtime_error("TAK-X frame_diff prefix sum overflow");
                    }
                    dst[static_cast<size_t>(i)] = v;
                }
            }
        }

        if (common_wb > 0) {
            int64_t const cwb_lim = kSampleSafetyLimit >> common_wb;
            for (int ch = 0; ch < channels; ++ch) {
                auto &dst = planar_out[static_cast<size_t>(ch)];
                for (int i = 0; i < n_samples; ++i) {
                    if (exceeds_safety_limit(dst[static_cast<size_t>(i)], cwb_lim)) {
                        throw std::runtime_error("TAK-X common wasted-bit shift overflow");
                    }
                    dst[static_cast<size_t>(i)] =
                        static_cast<int64_t>(static_cast<uint64_t>(dst[static_cast<size_t>(i)]) << common_wb);
                }
            }
        }
    }

} // namespace takx::detail
