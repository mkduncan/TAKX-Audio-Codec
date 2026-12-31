// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx_predictor_internal.hpp"

namespace takx::detail {

    // Experiment only: keep the n orders with the smallest estimate from the prediction error energies (n = 0: all).
    static void rx_pick_orders(std::vector<int> &orders, const std::vector<uint8_t> &gs,
                               const std::vector<std::vector<int32_t>> &qs, const std::vector<double> &E, int len,
                               int n) {
        if (n <= 0) return;
        std::vector<std::pair<double, int>> ranked;
        for (int o : orders) {
            if (o <= 0 || static_cast<size_t>(o) >= E.size()) continue;
            uint32_t hdr = 0xFFFFFFFFu;
            for (size_t g = 0; g < gs.size(); ++g) {
                std::vector<int32_t> const sub(qs[g].begin(), qs[g].begin() + o);
                hdr = std::min(hdr, static_cast<uint32_t>(estimate_parcor_pack_bits(sub, gs[g])));
            }
            double const e = std::max(1e-6, E[static_cast<size_t>(o)]);
            ranked.push_back({static_cast<double>(len) * 0.5 * takx::det::det_log2(e) + static_cast<double>(hdr), o});
        }
        std::stable_sort(ranked.begin(), ranked.end());
        std::vector<int> keep{0};
        for (size_t k = 0; k < ranked.size() && k < static_cast<size_t>(n); ++k) keep.push_back(ranked[k].second);
        std::stable_sort(keep.begin(), keep.end());
        orders = std::move(keep);
    }

    SubframeModel fit_subframe_model(const int64_t *full_x, int pos, int len, const TakxConfig &cfg,
                                     const RangeClamp &clamp, int64_t *res_out, bool fast_screen,
                                     int max_order_override) {
        SubframeModel out;
        const int64_t *x = full_x + pos;
        int const preset = std::clamp(cfg.preset, 0, 4);
        double const lambda = std::max(0.0, cfg.decode_complexity_lambda);
        double const tap_weight = lambda * (static_cast<double>(len) / 1024.0);

        std::vector<int> cand_orders;
        if (fast_screen) {
            if (preset >= 3) {
                cand_orders = {0, 4, 8, 16, 32, 64, 96};
            } else if (preset == 2) {
                cand_orders = {0, 4, 8, 16, 32, 64};
            } else {
                cand_orders = {0, 4, 8, 16, 32};
            }
        } else if (preset == 0) {
            cand_orders = {0, 4, 8, 12, 16};
            if (RX(ORD0, 16) >= 24) cand_orders.push_back(24);
            if (RX(ORD0, 16) >= 32) cand_orders.push_back(32);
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
        if (max_order_override > 0) {
            max_order = std::min(max_order, max_order_override);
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

        // Use up to min(pos, top_order) causal lookback samples for zero-edge-bias Burg estimation.
        int const lookback = std::min(pos, top_order);
        const int64_t *est_x = full_x + (pos - lookback);
        int const est_len = len + lookback;

        struct ParcorFamily {
            uint8_t grid = 0u;
            std::vector<int32_t> q;
        };
        std::vector<ParcorFamily> families;
        std::vector<double> guide_err;
        std::vector<int32_t> burg_q1, burg_q2;

        if (top_order > 0 && est_len >= 8) {
            if (fast_screen) {
                std::array<uint8_t, 1> const fs_grids{3u};
                std::vector<std::vector<int32_t>> tuk_qs;
                std::vector<double> E_fs;
                compute_windowed_parcor_multi(est_x, est_len, top_order, 1, fs_grids, tuk_qs, &E_fs);
                ParcorFamily tuk3{3u, std::move(tuk_qs[0])};
                if (static_cast<int>(E_fs.size()) > top_order) {
                    std::vector<std::pair<double, int>> fs_ranked;
                    for (int o : orders) {
                        if (o <= 0 || o > static_cast<int>(tuk3.q.size())) continue;
                        std::vector<int32_t> const sub_q(tuk3.q.begin(), tuk3.q.begin() + o);
                        double const hdr = static_cast<double>(estimate_parcor_pack_bits(sub_q, 3u));
                        double const e_o = std::max(1e-6, E_fs[static_cast<size_t>(o)]);
                        double const mdl = static_cast<double>(len) * 0.5 * takx::det::det_log2(e_o) + hdr +
                                           tap_weight * static_cast<double>(o);
                        fs_ranked.push_back({mdl, o});
                    }
                    if (!fs_ranked.empty()) {
                        std::stable_sort(fs_ranked.begin(), fs_ranked.end(), [](const auto &a, const auto &b) {
                            return (a.first != b.first) ? (a.first < b.first) : (a.second < b.second);
                        });
                        std::vector<int> pruned = {0};
                        int const take = std::min<int>(4, static_cast<int>(fs_ranked.size()));
                        for (int k = 0; k < take; ++k) pruned.push_back(fs_ranked[static_cast<size_t>(k)].second);
                        std::stable_sort(pruned.begin(), pruned.end());
                        orders = std::move(pruned);
                    }
                }
                families.push_back(std::move(tuk3));

                ParcorFamily burg0{0u, {}};
                compute_closed_loop_burg(est_x, est_len, std::min(top_order, 32), 0u, nullptr, burg0.q, nullptr,
                                         nullptr);
                families.push_back(std::move(burg0));
            } else if (preset == 0) {
                std::vector<uint8_t> gs{static_cast<uint8_t>(RX(GRID0, 0))};
                if (RX(GRID0B, -1) >= 0) gs.push_back(static_cast<uint8_t>(RX(GRID0B, -1)));
                std::vector<std::vector<int32_t>> qs0;
                std::vector<double> E0;
                compute_windowed_parcor_multi(est_x, est_len, top_order, RX(WIN0, 0), gs, qs0, &E0);
                rx_pick_orders(orders, gs, qs0, E0, len, RX(PICK0, 0));
                if (RX(BURG0, 0) != 1)
                    for (size_t g = 0; g < gs.size(); ++g) families.push_back(ParcorFamily{gs[g], std::move(qs0[g])});
                if (RX(BURG0, 0) != 0) {
                    ParcorFamily b0{0u, {}};
                    compute_closed_loop_burg(est_x, est_len, top_order, 0u, nullptr, b0.q, nullptr, nullptr);
                    families.push_back(std::move(b0));
                }
            } else if (RX(FAM, 0) != 0) {
                std::vector<uint8_t> gs{static_cast<uint8_t>(RX(GA, 1))};
                if (RX(GB, -1) >= 0) gs.push_back(static_cast<uint8_t>(RX(GB, -1)));
                if (RX(GC, -1) >= 0) gs.push_back(static_cast<uint8_t>(RX(GC, -1)));
                std::vector<std::vector<int32_t>> qs0;
                std::vector<double> E0;
                compute_windowed_parcor_multi(est_x, est_len, top_order, RX(FAM, 0) & 3, gs, qs0, &E0);
                rx_pick_orders(orders, gs, qs0, E0, len, RX(PICK, 0));
                for (size_t g = 0; g < gs.size(); ++g) families.push_back(ParcorFamily{gs[g], std::move(qs0[g])});
                if (RX(FAM, 0) >= 4) {
                    int const eff = *std::max_element(orders.begin(), orders.end());
                    std::array<uint8_t, 1> const gx{static_cast<uint8_t>(RX(GX, 1))};
                    std::vector<std::vector<int32_t>> qx;
                    compute_closed_loop_burg_multi(est_x, est_len, eff, gx[0], gx, nullptr, qx, nullptr, nullptr);
                    families.push_back(ParcorFamily{gx[0], std::move(qx[0])});
                }
            } else if (preset == 1) {
                ParcorFamily burg0{0u, {}};
                if (RX(PICK1, 0) > 0) {
                    std::vector<uint8_t> const gs{0u};
                    std::vector<std::vector<int32_t>> qb(1);
                    std::vector<double> Eb;
                    compute_closed_loop_burg(est_x, est_len, top_order, 0u, nullptr, qb[0], &Eb, nullptr);
                    rx_pick_orders(orders, gs, qb, Eb, len, RX(PICK1, 0));
                    burg0.q = std::move(qb[0]);
                } else {
                    compute_closed_loop_burg(est_x, est_len, top_order, 0u, nullptr, burg0.q, nullptr, nullptr);
                }
                families.push_back(std::move(burg0));

                ParcorFamily yw0{0u, {}};
                yw0.grid = static_cast<uint8_t>(RX(GRID1, 0));
                if (RX(NOYW, 0) == 0) compute_windowed_parcor(est_x, est_len, top_order, RX(WIN1, 0), yw0.grid, yw0.q);
                if (RX(NOYW, 0) == 0) families.push_back(std::move(yw0));
            } else {
                // Stage 1 MDL pruning of ALL orders > 0 via fast Yule-Walker energy before running Burg.
                std::array<uint8_t, 2> const yw_grids{0u, 3u};
                std::vector<std::vector<int32_t>> yw_qs;
                std::vector<double> E_yw;
                compute_windowed_parcor_multi(est_x, est_len, top_order, RX(WIN2, 0), yw_grids, yw_qs, &E_yw);
                if (static_cast<int>(E_yw.size()) > top_order) {
                    std::vector<int> pruned;
                    std::vector<std::pair<double, int>> hi_ranked;
                    for (int o : orders) {
                        if (o <= 32) {
                            pruned.push_back(o);
                            continue;
                        }
                        if (o > static_cast<int>(yw_qs[0].size())) continue;
                        std::vector<int32_t> const sub0(yw_qs[0].begin(), yw_qs[0].begin() + o);
                        std::vector<int32_t> const sub3(yw_qs[1].begin(), yw_qs[1].begin() + o);
                        uint32_t const hdr =
                            std::min(estimate_parcor_pack_bits(sub0, 0u), estimate_parcor_pack_bits(sub3, 3u));
                        double const e_o = std::max(1e-6, E_yw[static_cast<size_t>(o)]);
                        double const mdl = static_cast<double>(len) * 0.5 * takx::det::det_log2(e_o) +
                                           static_cast<double>(hdr) + tap_weight * static_cast<double>(o);
                        hi_ranked.push_back({mdl, o});
                    }
                    if (!hi_ranked.empty()) {
                        auto cmp_mdl = [](const auto &a, const auto &b) {
                            return (a.first != b.first) ? (a.first < b.first) : (a.second < b.second);
                        };
                        std::stable_sort(hi_ranked.begin(), hi_ranked.end(), cmp_mdl);
                        int const keep_hi = (preset == 2) ? 3 : ((preset == 3) ? 4 : (cfg.max_compression ? 7 : 6));
                        int const n_take = std::min<int>(keep_hi, static_cast<int>(hi_ranked.size()));
                        for (int k = 0; k < n_take; ++k) pruned.push_back(hi_ranked[static_cast<size_t>(k)].second);
                    }
                    std::stable_sort(pruned.begin(), pruned.end());
                    orders = std::move(pruned);
                }
                int const eff_top = *std::max_element(orders.begin(), orders.end());

                if (eff_top > 0) {
                    if (preset == 3) {
                        std::array<uint8_t, 4> const g0123{0u, 1u, 2u, 3u};
                        std::vector<std::vector<int32_t>> b_all;
                        uint8_t const drv = 0u;
                        compute_closed_loop_burg_multi(est_x, est_len, eff_top, drv, g0123, nullptr, b_all, nullptr,
                                                       &guide_err);
                        families.push_back(ParcorFamily{0u, std::move(b_all[0])});
                        families.push_back(ParcorFamily{3u, std::move(b_all[3])});
                        burg_q1 = std::move(b_all[1]);
                        burg_q2 = std::move(b_all[2]);
                    } else {
                        std::array<uint8_t, 2> const g01{0u, 1u};
                        std::vector<std::vector<int32_t>> b01;
                        compute_closed_loop_burg_multi(est_x, est_len, eff_top, 0u, g01, nullptr, b01, nullptr,
                                                       &guide_err);
                        families.push_back(ParcorFamily{0u, std::move(b01[0])});
                        burg_q1 = std::move(b01[1]);

                        std::array<uint8_t, 2> const g32{3u, 2u};
                        std::vector<std::vector<int32_t>> b32;
                        compute_closed_loop_burg_multi(est_x, est_len, eff_top, 3u, g32, nullptr, b32, nullptr,
                                                       nullptr);
                        families.push_back(ParcorFamily{3u, std::move(b32[0])});
                        burg_q2 = std::move(b32[1]);
                    }

                    yw_qs[0].resize(static_cast<size_t>(eff_top));
                    yw_qs[1].resize(static_cast<size_t>(eff_top));
                    families.push_back(ParcorFamily{0u, std::move(yw_qs[0])});
                    families.push_back(ParcorFamily{3u, std::move(yw_qs[1])});
                }
            }
        }

        bool const use_ggd_cost = false;
        auto sf_res_bits = [&](const int64_t *r) -> double { return rans::estimate_residual_bits(r, len); };

        std::vector<int32_t> best_q;
        std::vector<int32_t> best_c_direct;
        bool best_is_direct = false;
        int best_qbits = 13;
        uint8_t best_grid = 0u;
        int best_dshift = 0;
        std::vector<int64_t> best_e1(static_cast<size_t>(len));
        std::memcpy(best_e1.data(), x, static_cast<size_t>(len) * sizeof(int64_t));

        LpcProbeLayout const probe = make_lpc_probe_layout(len, 16, false);
        bool const use_probe = (probe.n_blocks > 0);
        std::vector<int64_t> probe_tmp;
        double best_j = 0.0;
        if (use_probe) {
            probe_tmp.resize(static_cast<size_t>(probe.total_samples));
            extract_probe_from_full(best_e1.data(), probe, probe_tmp.data());
            best_j = rans::estimate_residual_bits(probe_tmp.data(), probe.total_samples) * probe.scale + 8.0;
        } else {
            best_j = sf_res_bits(best_e1.data()) + 8.0;
        }

        struct LpcShortCand {
            bool is_direct = false;
            std::vector<int32_t> coeff;
            uint8_t grid = 0u;
            int qbits = 13;
            int dsh = 0;
            double probe_j = 0.0;
            size_t seq = 0;
        };
        std::vector<LpcShortCand> shortlist;
        size_t cand_seq = 0;
        size_t const kTopFinal = (!fast_screen && RX(SHORTL, 0) > 0) ? static_cast<size_t>(RX(SHORTL, 0)) : fast_screen ? size_t{2}
                                             : ((preset >= 4) ? (cfg.max_compression ? size_t{16} : size_t{12})
                                                              : ((preset == 3) ? size_t{4} : size_t{6}));
        auto record_shortlist = [&](bool is_direct, const std::vector<int32_t> &coeff, uint8_t grid, int qbits, int dsh,
                                    double probe_j) {
            for (auto &sc : shortlist) {
                if (sc.is_direct == is_direct && sc.grid == grid && sc.qbits == qbits && sc.dsh == dsh &&
                    sc.coeff == coeff) {
                    if (probe_j < sc.probe_j) sc.probe_j = probe_j;
                    return;
                }
            }
            shortlist.push_back(LpcShortCand{is_direct, coeff, grid, qbits, dsh, probe_j, cand_seq++});
            std::stable_sort(shortlist.begin(), shortlist.end(), [](const LpcShortCand &a, const LpcShortCand &b) {
                return (a.probe_j != b.probe_j) ? (a.probe_j < b.probe_j) : (a.seq < b.seq);
            });
            if (shortlist.size() > kTopFinal) shortlist.resize(kTopFinal);
        };

        ExpandedLpc exp_lpc;
        thread_local std::array<PreparedLpcInput, 13> tl_prep_by_dsh;
        uint16_t prep_valid_mask = 0u;
        bool const can_prep = (max_order >= 1 && len > 0);
        if (can_prep) {
            fill_prepared_lpc_input(full_x, std::max(0, pos - max_order), pos + len, 0, tl_prep_by_dsh[0]);
            prep_valid_mask |= uint16_t{1u};
        } else {
            tl_prep_by_dsh[0].end = 0;
        }
        auto prep_for = [&](int dsh) -> const PreparedLpcInput * {
            if (!can_prep || dsh < 0 || dsh >= static_cast<int>(tl_prep_by_dsh.size())) return nullptr;
            uint16_t const bit = static_cast<uint16_t>(uint16_t{1u} << dsh);
            if ((prep_valid_mask & bit) == 0u) {
                fill_prepared_lpc_input(full_x, std::max(0, pos - max_order), pos + len, dsh,
                                        tl_prep_by_dsh[static_cast<size_t>(dsh)]);
                prep_valid_mask |= bit;
            }
            auto const &p = tl_prep_by_dsh[static_cast<size_t>(dsh)];
            return (p.end > p.base) ? &p : nullptr;
        };

        struct ProbeEvalSlot {
            uint32_t gen = 0u;
            uint64_t hash = 0ULL;
            int order = 0;
            int qbits = 0;
            int dsh = 0;
            int prog_len = 0;
            bool ok = false;
            double res_bits = 0.0;
            size_t coeff_off = 0u;
        };
        constexpr size_t kProbeCacheSlots = 256u;
        struct ProbeEvalCache {
            uint32_t gen = 0u;
            int cur_pos = 0;
            std::array<ProbeEvalSlot, kProbeCacheSlots> slots{};
            std::vector<int32_t> coeff_pool;

            void begin_subframe(int pos_in) noexcept {
                ++gen;
                if (gen == 0u) {
                    slots.fill(ProbeEvalSlot{});
                    gen = 1u;
                }
                cur_pos = pos_in;
                coeff_pool.clear();
            }

            static int active_prog_len(const ExpandedLpc &lpc, int pos_in) noexcept {
                int const lim = std::min(lpc.order, lpc.prog_len);
                return (pos_in < lim && lim > 1) ? lim : 0;
            }

            static uint64_t hash_i32_span(uint64_t h, const int32_t *data, int n) noexcept {
                int j = 0;
                for (; j + 1 < n; j += 2) {
                    uint64_t const v = static_cast<uint64_t>(static_cast<uint32_t>(data[j])) |
                                       (static_cast<uint64_t>(static_cast<uint32_t>(data[j + 1])) << 32);
                    h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
                }
                if (j < n) {
                    uint64_t const v = static_cast<uint64_t>(static_cast<uint32_t>(data[j]));
                    h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
                }
                return h;
            }

            static uint64_t hash_lpc(const ExpandedLpc &lpc, int dsh, int pos_in) noexcept {
                int const plen = active_prog_len(lpc, pos_in);
                uint64_t h = 0x9E3779B97F4A7C15ULL ^ static_cast<uint64_t>(lpc.order) ^
                             (static_cast<uint64_t>(lpc.qbits) << 16) ^ (static_cast<uint64_t>(dsh) << 24) ^
                             (static_cast<uint64_t>(plen) << 32);
                h = hash_i32_span(h, lpc.c_rev32.data(), lpc.order);
                if (plen > 0) {
                    int const pstart = std::max(1, pos_in);
                    for (int gi = pstart; gi < plen; ++gi) {
                        h = hash_i32_span(h, lpc.prog_rev_row(gi), gi);
                    }
                }
                return h;
            }

            static bool prog_rows_equal(const int32_t *stored, const ExpandedLpc &lpc, int pstart, int plen) noexcept {
                for (int gi = pstart; gi < plen; ++gi) {
                    if (std::memcmp(stored, lpc.prog_rev_row(gi), static_cast<size_t>(gi) * sizeof(int32_t)) != 0) {
                        return false;
                    }
                    stored += gi;
                }
                return true;
            }

            static bool same_lpc(const ExpandedLpc &la, const ExpandedLpc &lb, int pos_in) noexcept {
                if (la.order != lb.order || la.qbits != lb.qbits) return false;
                int const plen = active_prog_len(la, pos_in);
                if (plen != active_prog_len(lb, pos_in)) return false;
                if (la.order > 0 && std::memcmp(la.c_rev32.data(), lb.c_rev32.data(),
                                                static_cast<size_t>(la.order) * sizeof(int32_t)) != 0) {
                    return false;
                }
                if (plen > 0) {
                    int const pstart = std::max(1, pos_in);
                    for (int gi = pstart; gi < plen; ++gi) {
                        if (std::memcmp(la.prog_rev_row(gi), lb.prog_rev_row(gi),
                                        static_cast<size_t>(gi) * sizeof(int32_t)) != 0) {
                            return false;
                        }
                    }
                }
                return true;
            }

            bool lookup(const ExpandedLpc &lpc, int dsh, uint64_t h, bool &ok_out, double &bits_out) const noexcept {
                int const plen = active_prog_len(lpc, cur_pos);
                int const pstart = std::max(1, cur_pos);
                size_t const mask = kProbeCacheSlots - 1u;
                size_t idx = static_cast<size_t>(h) & mask;
                for (size_t step = 0; step < 8u; ++step) {
                    auto const &sl = slots[idx];
                    if (sl.gen != gen) return false;
                    if (sl.hash == h && sl.order == lpc.order && sl.qbits == lpc.qbits && sl.dsh == dsh &&
                        sl.prog_len == plen &&
                        (lpc.order == 0 || std::memcmp(coeff_pool.data() + sl.coeff_off, lpc.c_rev32.data(),
                                                       static_cast<size_t>(lpc.order) * sizeof(int32_t)) == 0) &&
                        (plen == 0 || prog_rows_equal(coeff_pool.data() + sl.coeff_off + static_cast<size_t>(lpc.order),
                                                      lpc, pstart, plen))) {
                        ok_out = sl.ok;
                        bits_out = sl.res_bits;
                        return true;
                    }
                    idx = (idx + 1u) & mask;
                }
                return false;
            }

            void insert(const ExpandedLpc &lpc, int dsh, uint64_t h, bool ok, double bits) {
                int const plen = active_prog_len(lpc, cur_pos);
                int const pstart = std::max(1, cur_pos);
                size_t const mask = kProbeCacheSlots - 1u;
                size_t idx = static_cast<size_t>(h) & mask;
                size_t dst = idx;
                for (size_t step = 0; step < 8u; ++step) {
                    if (slots[idx].gen != gen) {
                        dst = idx;
                        break;
                    }
                    idx = (idx + 1u) & mask;
                }
                size_t const off = coeff_pool.size();
                size_t const ord_u = static_cast<size_t>(lpc.order);
                size_t const prog_elems =
                    (plen > pstart) ? (static_cast<size_t>(plen - pstart) * static_cast<size_t>(pstart + plen - 1)) / 2u
                                    : 0u;
                coeff_pool.resize(off + ord_u + prog_elems);
                int32_t *out_p = coeff_pool.data() + off;
                if (lpc.order > 0) {
                    std::memcpy(out_p, lpc.c_rev32.data(), ord_u * sizeof(int32_t));
                    out_p += ord_u;
                }
                if (plen > pstart) {
                    for (int gi = pstart; gi < plen; ++gi) {
                        size_t const gi_u = static_cast<size_t>(gi);
                        std::memcpy(out_p, lpc.prog_rev_row(gi), gi_u * sizeof(int32_t));
                        out_p += gi_u;
                    }
                }
                slots[dst] = ProbeEvalSlot{gen, h, lpc.order, lpc.qbits, dsh, plen, ok, bits, off};
            }
        };
        thread_local ProbeEvalCache tl_probe_cache;
        tl_probe_cache.begin_subframe(pos);

        auto eval_probe_cached = [&](const ExpandedLpc &lpc, int dsh, double &res_bits_out) -> bool {
            uint64_t const h = ProbeEvalCache::hash_lpc(lpc, dsh, pos);
            bool ok = false;
            if (tl_probe_cache.lookup(lpc, dsh, h, ok, res_bits_out)) return ok;
            ok =
                use_probe
                    ? eval_expanded_lpc_fwd_probe_bits(full_x, pos, probe, lpc, dsh, clamp, prep_for(dsh), res_bits_out)
                    : eval_expanded_lpc_fwd_full_bits(full_x, pos, len, lpc, dsh, clamp, prep_for(dsh), res_bits_out);
            tl_probe_cache.insert(lpc, dsh, h, ok, res_bits_out);
            return ok;
        };

        auto prefetch_probe_pair = [&](const ExpandedLpc &la, const ExpandedLpc &lb, int dsh) {
            uint64_t const ha = ProbeEvalCache::hash_lpc(la, dsh, pos);
            uint64_t const hb = ProbeEvalCache::hash_lpc(lb, dsh, pos);
            bool ok_a = false, ok_b = false;
            double bits_a = 0.0, bits_b = 0.0;
            bool const hit_a = tl_probe_cache.lookup(la, dsh, ha, ok_a, bits_a);
            bool const hit_b = tl_probe_cache.lookup(lb, dsh, hb, ok_b, bits_b);
            if (!hit_a && !hit_b) {
                if (ha == hb && ProbeEvalCache::same_lpc(la, lb, pos)) {
                    ok_a = use_probe ? eval_expanded_lpc_fwd_probe_bits(full_x, pos, probe, la, dsh, clamp,
                                                                        prep_for(dsh), bits_a)
                                     : eval_expanded_lpc_fwd_full_bits(full_x, pos, len, la, dsh, clamp, prep_for(dsh),
                                                                       bits_a);
                    tl_probe_cache.insert(la, dsh, ha, ok_a, bits_a);
                } else {
                    if (use_probe) {
                        eval_expanded_lpc_fwd_probe_bits_pair(full_x, pos, probe, la, lb, dsh, clamp, prep_for(dsh),
                                                              ok_a, bits_a, ok_b, bits_b);
                    } else {
                        eval_expanded_lpc_fwd_full_bits_pair(full_x, pos, len, la, lb, dsh, clamp, prep_for(dsh), ok_a,
                                                             bits_a, ok_b, bits_b);
                    }
                    tl_probe_cache.insert(la, dsh, ha, ok_a, bits_a);
                    tl_probe_cache.insert(lb, dsh, hb, ok_b, bits_b);
                }
            }
        };

        auto try_parcor = [&](const std::vector<int32_t> &cand_q, uint8_t grid, int qbits, int dsh,
                              double *j_out = nullptr, const LevinsonState *prefix = nullptr,
                              const ExpandedLpc *pre_exp = nullptr) {
            if (j_out != nullptr) *j_out = std::numeric_limits<double>::infinity();
            const ExpandedLpc *lpc_ptr = pre_exp;
            if (lpc_ptr == nullptr) {
                if (!try_expand_parcor_levinson_with_prefix(cand_q, grid, pos == 0, exp_lpc, qbits, prefix)) return;
                lpc_ptr = &exp_lpc;
            }
            const ExpandedLpc &cur_lpc = *lpc_ptr;
            double const hdr_bits =
                static_cast<double>(estimate_parcor_pack_bits(cand_q, grid)) + (dsh > 0 ? 8.0 : 0.0);
            double j = 0.0;
            if (use_probe) {
                count_lpc_cand(static_cast<uint64_t>(probe.total_samples) * static_cast<uint64_t>(cur_lpc.order));
                double res_bits = 0.0;
                if (!eval_probe_cached(cur_lpc, dsh, res_bits)) return;
                j = res_bits * probe.scale + hdr_bits + tap_weight * static_cast<double>(cur_lpc.order);
                record_shortlist(false, cand_q, grid, qbits, dsh, j);
            } else {
                count_lpc_cand(static_cast<uint64_t>(len) * static_cast<uint64_t>(cur_lpc.order));
                double res_bits = 0.0;
                if (!eval_probe_cached(cur_lpc, dsh, res_bits)) return;
                j = res_bits + hdr_bits + tap_weight * static_cast<double>(cur_lpc.order);
            }
            if (j_out != nullptr) *j_out = j;
            if (j < best_j) {
                best_j = j;
                best_q = cand_q;
                best_c_direct.clear();
                best_is_direct = false;
                best_qbits = qbits;
                best_grid = grid;
                best_dshift = dsh;
            }
        };

        auto try_direct_q15 = [&](const std::vector<int32_t> &c_lag, int dsh, const ExpandedLpc *pre_exp = nullptr) {
            const ExpandedLpc *lpc_ptr = pre_exp;
            if (lpc_ptr == nullptr) {
                expand_direct_lpc_q15(c_lag, exp_lpc);
                lpc_ptr = &exp_lpc;
            }
            const ExpandedLpc &cur_lpc = *lpc_ptr;
            if (cur_lpc.order <= 0) return;
            double const hdr_bits = static_cast<double>(estimate_direct_lpc_pack_bits(c_lag)) + (dsh > 0 ? 8.0 : 0.0);
            double j = 0.0;
            if (use_probe) {
                count_lpc_cand(static_cast<uint64_t>(probe.total_samples) * static_cast<uint64_t>(cur_lpc.order));
                double res_bits = 0.0;
                if (!eval_probe_cached(cur_lpc, dsh, res_bits)) return;
                j = res_bits * probe.scale + hdr_bits + tap_weight * static_cast<double>(cur_lpc.order);
                record_shortlist(true, c_lag, 0u, 15, dsh, j);
            } else {
                count_lpc_cand(static_cast<uint64_t>(len) * static_cast<uint64_t>(cur_lpc.order));
                double res_bits = 0.0;
                if (!eval_probe_cached(cur_lpc, dsh, res_bits)) return;
                j = res_bits + hdr_bits + tap_weight * static_cast<double>(cur_lpc.order);
            }
            if (j < best_j) {
                best_j = j;
                best_c_direct = c_lag;
                best_q.clear();
                best_is_direct = true;
                best_qbits = 15;
                best_grid = 0u;
                best_dshift = dsh;
            }
        };

        if (max_order >= 1) {
            try_parcor({quant_parcor_code(0, -0.9998, 2u)}, 2u, 13, 0);
        }

        // Use Q15 PARCOR by default on preset >= 1 (0 extra header bits, 4x finer LPC precision).
        int const primary_qb = (!fast_screen && (preset >= 1 || RX(QB0, 13) == 15)) ? 15 : 13;

        // 2-Stage Family Pruning: evaluate primary families (burg0, burg3) across all orders first,
        // then evaluate secondary estimators only on the top-ranked orders.
        size_t const n_primary =
            std::min<size_t>(families.size(), (preset >= 2 && !fast_screen && RX(FAM, 0) == 0) ? 2u : families.size());
        std::vector<std::pair<double, int>> ord_scores;
        ord_scores.reserve(orders.size());

        std::vector<LevinsonState> primary_states(n_primary);
        std::vector<uint8_t> primary_state_ok(n_primary, static_cast<uint8_t>(pos != 0 ? 1u : 0u));

        ExpandedLpc pair_exp_a{}, pair_exp_b{};
        for (int o : orders) {
            if (o <= 0) continue;
            double best_o_j = std::numeric_limits<double>::infinity();
            if (n_primary == 2u && static_cast<int>(families[0].q.size()) >= o &&
                static_cast<int>(families[1].q.size()) >= o) {
                const LevinsonState *pfx0 = nullptr;
                const LevinsonState *pfx1 = nullptr;
                if (primary_state_ok[0] != 0u) {
                    if (advance_levinson_state(families[0].q.data(), o - 1, families[0].grid, primary_states[0])) {
                        pfx0 = (primary_states[0].stage > 0) ? &primary_states[0] : nullptr;
                    } else {
                        primary_state_ok[0] = 0u;
                    }
                }
                if (primary_state_ok[1] != 0u) {
                    if (advance_levinson_state(families[1].q.data(), o - 1, families[1].grid, primary_states[1])) {
                        pfx1 = (primary_states[1].stage > 0) ? &primary_states[1] : nullptr;
                    } else {
                        primary_state_ok[1] = 0u;
                    }
                }
                std::vector<int32_t> sq0(families[0].q.begin(), families[0].q.begin() + o);
                std::vector<int32_t> sq1(families[1].q.begin(), families[1].q.begin() + o);
                bool const ok0 = try_expand_parcor_levinson_with_prefix(sq0, families[0].grid, pos == 0, pair_exp_a,
                                                                        primary_qb, pfx0);
                bool const ok1 = try_expand_parcor_levinson_with_prefix(sq1, families[1].grid, pos == 0, pair_exp_b,
                                                                        primary_qb, pfx1);
                if (ok0 && ok1) prefetch_probe_pair(pair_exp_a, pair_exp_b, 0);
                if (ok0) {
                    double cand_j = std::numeric_limits<double>::infinity();
                    try_parcor(sq0, families[0].grid, primary_qb, 0, &cand_j, pfx0, &pair_exp_a);
                    best_o_j = std::min(best_o_j, cand_j);
                }
                if (ok1) {
                    double cand_j = std::numeric_limits<double>::infinity();
                    try_parcor(sq1, families[1].grid, primary_qb, 0, &cand_j, pfx1, &pair_exp_b);
                    best_o_j = std::min(best_o_j, cand_j);
                }
            } else {
                for (size_t fi = 0; fi < n_primary; ++fi) {
                    const auto &fam = families[fi];
                    if (static_cast<int>(fam.q.size()) >= o) {
                        const LevinsonState *pfx = nullptr;
                        if (primary_state_ok[fi] != 0u) {
                            if (advance_levinson_state(fam.q.data(), o - 1, fam.grid, primary_states[fi])) {
                                pfx = (primary_states[fi].stage > 0) ? &primary_states[fi] : nullptr;
                            } else {
                                primary_state_ok[fi] = 0u;
                            }
                        }
                        std::vector<int32_t> sub_q(fam.q.begin(), fam.q.begin() + o);
                        double cand_j = std::numeric_limits<double>::infinity();
                        try_parcor(sub_q, fam.grid, primary_qb, 0, &cand_j, pfx);
                        best_o_j = std::min(best_o_j, cand_j);
                    }
                }
            }
            ord_scores.push_back({best_o_j, o});
        }

        if (!ord_scores.empty()) {
            std::stable_sort(ord_scores.begin(), ord_scores.end(), [](const auto &a, const auto &b) {
                return (a.first != b.first) ? (a.first < b.first) : (a.second < b.second);
            });
            auto build_prefix_map = [&](const std::vector<int32_t> &qvec, uint8_t grid, int limit_k) {
                std::vector<std::pair<int, LevinsonState>> out_map;
                if (pos == 0 || qvec.empty() || limit_k <= 0) return out_map;
                std::vector<int> uniq;
                uniq.reserve(static_cast<size_t>(limit_k));
                for (int k = 0; k < limit_k; ++k) {
                    int const o = ord_scores[static_cast<size_t>(k)].second;
                    if (o > 0 && o <= static_cast<int>(qvec.size())) uniq.push_back(o);
                }
                std::stable_sort(uniq.begin(), uniq.end());
                uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());
                LevinsonState st{};
                for (int o : uniq) {
                    if (!advance_levinson_state(qvec.data(), o - 1, grid, st)) break;
                    out_map.push_back({o, st});
                }
                return out_map;
            };
            auto find_prefix = [](const std::vector<std::pair<int, LevinsonState>> &m, int o) -> const LevinsonState * {
                for (const auto &kv : m) {
                    if (kv.first == o) return (kv.second.stage > 0) ? &kv.second : nullptr;
                }
                return nullptr;
            };
            if (n_primary < families.size()) {
                int const keep_sec =
                    (preset >= 4 && cfg.max_compression) ? 7 : ((preset >= 4) ? 5 : ((preset == 3) ? 3 : 4));
                int const n_take = std::min<int>(keep_sec, static_cast<int>(ord_scores.size()));
                std::vector<std::vector<std::pair<int, LevinsonState>>> sec_pfxs;
                sec_pfxs.reserve(families.size() - n_primary);
                for (size_t fi = n_primary; fi < families.size(); ++fi) {
                    sec_pfxs.push_back(build_prefix_map(families[fi].q, families[fi].grid, n_take));
                }
                for (int k = 0; k < n_take; ++k) {
                    int const o = ord_scores[static_cast<size_t>(k)].second;
                    if (families.size() - n_primary == 2u && static_cast<int>(families[n_primary].q.size()) >= o &&
                        static_cast<int>(families[n_primary + 1u].q.size()) >= o) {
                        const auto &fa = families[n_primary];
                        const auto &fb = families[n_primary + 1u];
                        const LevinsonState *pa = find_prefix(sec_pfxs[0], o);
                        const LevinsonState *pb = find_prefix(sec_pfxs[1], o);
                        std::vector<int32_t> sqa(fa.q.begin(), fa.q.begin() + o);
                        std::vector<int32_t> sqb(fb.q.begin(), fb.q.begin() + o);
                        bool const oka =
                            try_expand_parcor_levinson_with_prefix(sqa, fa.grid, pos == 0, pair_exp_a, primary_qb, pa);
                        bool const okb =
                            try_expand_parcor_levinson_with_prefix(sqb, fb.grid, pos == 0, pair_exp_b, primary_qb, pb);
                        if (oka && okb) prefetch_probe_pair(pair_exp_a, pair_exp_b, 0);
                        if (oka) try_parcor(sqa, fa.grid, primary_qb, 0, nullptr, pa, &pair_exp_a);
                        if (okb) try_parcor(sqb, fb.grid, primary_qb, 0, nullptr, pb, &pair_exp_b);
                    } else {
                        for (size_t fi = n_primary; fi < families.size(); ++fi) {
                            const auto &fam = families[fi];
                            if (static_cast<int>(fam.q.size()) >= o) {
                                std::vector<int32_t> sub_q(fam.q.begin(), fam.q.begin() + o);
                                try_parcor(sub_q, fam.grid, primary_qb, 0, nullptr,
                                           find_prefix(sec_pfxs[fi - n_primary], o));
                            }
                        }
                    }
                }
                if (!fast_screen && preset >= 2 && RX(NOIRLS, 0) == 0 && static_cast<int>(guide_err.size()) == est_len && est_len >= 48) {
                    int max_sec_o = 0;
                    for (int k = 0; k < n_take; ++k) {
                        max_sec_o = std::max(max_sec_o, ord_scores[static_cast<size_t>(k)].second);
                    }
                    if (max_sec_o > 0) {
                        double sum_abs = 0.0;
                        for (int i = 16; i < est_len; ++i) sum_abs += std::abs(guide_err[static_cast<size_t>(i)]);
                        double const ma = sum_abs / static_cast<double>(std::max(1, est_len - 16));
                        if (ma > 1e-6) {
                            double const eps = 0.25 * ma;
                            std::vector<double> wts(static_cast<size_t>(est_len), 1.0);
                            for (int i = 0; i < est_len; ++i) {
                                wts[static_cast<size_t>(i)] = 1.0 / (eps + std::abs(guide_err[static_cast<size_t>(i)]));
                            }
                            uint8_t const ig = (max_sec_o > 24) ? uint8_t{3u} : uint8_t{0u};
                            std::array<uint8_t, 3> const irls_grids{3u, 0u, 1u};
                            std::vector<std::vector<int32_t>> irls_qs;
                            compute_closed_loop_burg_multi(est_x, est_len, max_sec_o, ig, irls_grids, wts.data(),
                                                           irls_qs, nullptr, nullptr);
                            size_t const main_idx = (ig == 3u) ? size_t{0} : size_t{1};
                            size_t const alt_idx = size_t{1} - main_idx;
                            auto irls_main_pfx = build_prefix_map(irls_qs[main_idx], ig, n_take);
                            auto irls_alt_pfx = (preset >= 3)
                                                    ? build_prefix_map(irls_qs[alt_idx], irls_grids[alt_idx], n_take)
                                                    : std::vector<std::pair<int, LevinsonState>>{};
                            auto irls_g1_pfx = (preset >= 3) ? build_prefix_map(irls_qs[2], 1u,
                                                                                std::min(n_take, (preset >= 4) ? 3 : 2))
                                                             : std::vector<std::pair<int, LevinsonState>>{};
                            if (preset >= 3 && n_take >= 2) {
                                int const o0 = ord_scores[0].second;
                                int const o1 = ord_scores[1].second;
                                if (o0 > 0 && o1 > 0 && o0 <= static_cast<int>(irls_qs[2].size()) &&
                                    o1 <= static_cast<int>(irls_qs[2].size())) {
                                    std::vector<int32_t> gq0(irls_qs[2].begin(), irls_qs[2].begin() + o0);
                                    std::vector<int32_t> gq1(irls_qs[2].begin(), irls_qs[2].begin() + o1);
                                    bool const ok0 = try_expand_parcor_levinson_with_prefix(
                                        gq0, 1u, pos == 0, pair_exp_a, primary_qb, find_prefix(irls_g1_pfx, o0));
                                    bool const ok1 = try_expand_parcor_levinson_with_prefix(
                                        gq1, 1u, pos == 0, pair_exp_b, primary_qb, find_prefix(irls_g1_pfx, o1));
                                    if (ok0 && ok1) prefetch_probe_pair(pair_exp_a, pair_exp_b, 0);
                                }
                            }
                            for (int k = 0; k < n_take; ++k) {
                                int const o = ord_scores[static_cast<size_t>(k)].second;
                                if (preset >= 3 && o > 0 && o <= static_cast<int>(irls_qs[main_idx].size()) &&
                                    o <= static_cast<int>(irls_qs[alt_idx].size())) {
                                    std::vector<int32_t> sqa(irls_qs[main_idx].begin(), irls_qs[main_idx].begin() + o);
                                    std::vector<int32_t> sqb(irls_qs[alt_idx].begin(), irls_qs[alt_idx].begin() + o);
                                    const LevinsonState *pa = find_prefix(irls_main_pfx, o);
                                    const LevinsonState *pb = find_prefix(irls_alt_pfx, o);
                                    bool const oka = try_expand_parcor_levinson_with_prefix(sqa, ig, pos == 0,
                                                                                            pair_exp_a, primary_qb, pa);
                                    bool const okb = try_expand_parcor_levinson_with_prefix(
                                        sqb, irls_grids[alt_idx], pos == 0, pair_exp_b, primary_qb, pb);
                                    if (oka && okb) prefetch_probe_pair(pair_exp_a, pair_exp_b, 0);
                                    if (oka) try_parcor(sqa, ig, primary_qb, 0, nullptr, pa, &pair_exp_a);
                                    if (okb)
                                        try_parcor(sqb, irls_grids[alt_idx], primary_qb, 0, nullptr, pb, &pair_exp_b);
                                } else {
                                    if (o > 0 && o <= static_cast<int>(irls_qs[main_idx].size())) {
                                        std::vector<int32_t> sub_q(irls_qs[main_idx].begin(),
                                                                   irls_qs[main_idx].begin() + o);
                                        try_parcor(sub_q, ig, primary_qb, 0, nullptr, find_prefix(irls_main_pfx, o));
                                    }
                                    if (preset >= 3 && o > 0 && o <= static_cast<int>(irls_qs[alt_idx].size())) {
                                        std::vector<int32_t> sub_q(irls_qs[alt_idx].begin(),
                                                                   irls_qs[alt_idx].begin() + o);
                                        try_parcor(sub_q, irls_grids[alt_idx], primary_qb, 0, nullptr,
                                                   find_prefix(irls_alt_pfx, o));
                                    }
                                }
                                if (preset >= 3 && k < ((preset >= 4) ? 3 : 2) && o > 0 &&
                                    o <= static_cast<int>(irls_qs[2].size())) {
                                    std::vector<int32_t> sub_q(irls_qs[2].begin(), irls_qs[2].begin() + o);
                                    try_parcor(sub_q, 1u, primary_qb, 0, nullptr, find_prefix(irls_g1_pfx, o));
                                }
                            }
                        }
                    }
                }
            }
            if (!fast_screen && preset >= 3 && est_len >= 8) {
                int const n_tuk = std::min<int>((preset >= 4) ? 4 : 3, static_cast<int>(ord_scores.size()));
                int max_tuk_o = 0;
                for (int k = 0; k < n_tuk; ++k) {
                    max_tuk_o = std::max(max_tuk_o, ord_scores[static_cast<size_t>(k)].second);
                }
                if (max_tuk_o > 0) {
                    std::array<uint8_t, 2> const tuk_grids{0u, 2u};
                    std::vector<std::vector<int32_t>> tuk_qs;
                    compute_windowed_parcor_multi(est_x, est_len, max_tuk_o, 1, tuk_grids, tuk_qs);
                    auto tuk0_pfx = build_prefix_map(tuk_qs[0], 0u, n_tuk);
                    auto tuk2_pfx = build_prefix_map(tuk_qs[1], 2u, n_tuk);
                    for (int k = 0; k < n_tuk; ++k) {
                        int const o = ord_scores[static_cast<size_t>(k)].second;
                        if (o <= 0) continue;
                        bool const has0 = (static_cast<int>(tuk_qs[0].size()) >= o);
                        bool const has2 = (static_cast<int>(tuk_qs[1].size()) >= o);
                        if (has0 && has2) {
                            std::vector<int32_t> tq0(tuk_qs[0].begin(), tuk_qs[0].begin() + o);
                            std::vector<int32_t> tq2(tuk_qs[1].begin(), tuk_qs[1].begin() + o);
                            const LevinsonState *p0 = find_prefix(tuk0_pfx, o);
                            const LevinsonState *p2 = find_prefix(tuk2_pfx, o);
                            bool const ok0 =
                                try_expand_parcor_levinson_with_prefix(tq0, 0u, pos == 0, pair_exp_a, primary_qb, p0);
                            bool const ok2 =
                                try_expand_parcor_levinson_with_prefix(tq2, 2u, pos == 0, pair_exp_b, primary_qb, p2);
                            if (ok0 && ok2) prefetch_probe_pair(pair_exp_a, pair_exp_b, 0);
                            if (ok0) try_parcor(tq0, 0u, primary_qb, 0, nullptr, p0, &pair_exp_a);
                            if (ok2) try_parcor(tq2, 2u, primary_qb, 0, nullptr, p2, &pair_exp_b);
                        } else {
                            if (has0) {
                                std::vector<int32_t> tq0(tuk_qs[0].begin(), tuk_qs[0].begin() + o);
                                try_parcor(tq0, 0u, primary_qb, 0, nullptr, find_prefix(tuk0_pfx, o));
                            }
                            if (has2) {
                                std::vector<int32_t> tq2(tuk_qs[1].begin(), tuk_qs[1].begin() + o);
                                try_parcor(tq2, 2u, primary_qb, 0, nullptr, find_prefix(tuk2_pfx, o));
                            }
                        }
                    }
                    int const n_hann = std::min<int>((preset >= 4) ? 3 : 2, n_tuk);
                    int max_hann_o = 0;
                    for (int k = 0; k < n_hann; ++k) {
                        max_hann_o = std::max(max_hann_o, ord_scores[static_cast<size_t>(k)].second);
                    }
                    if (max_hann_o > 0 && est_len >= 256) {
                        std::vector<int32_t> hann1_q;
                        compute_windowed_parcor(est_x, est_len, max_hann_o, 2, 1u, hann1_q);
                        auto hann1_pfx = build_prefix_map(hann1_q, 1u, n_hann);
                        if (n_hann >= 2) {
                            int const o0 = ord_scores[0].second;
                            int const o1 = ord_scores[1].second;
                            if (o0 > 0 && o1 > 0 && o0 <= static_cast<int>(hann1_q.size()) &&
                                o1 <= static_cast<int>(hann1_q.size())) {
                                std::vector<int32_t> hq0(hann1_q.begin(), hann1_q.begin() + o0);
                                std::vector<int32_t> hq1(hann1_q.begin(), hann1_q.begin() + o1);
                                bool const ok0 = try_expand_parcor_levinson_with_prefix(
                                    hq0, 1u, pos == 0, pair_exp_a, primary_qb, find_prefix(hann1_pfx, o0));
                                bool const ok1 = try_expand_parcor_levinson_with_prefix(
                                    hq1, 1u, pos == 0, pair_exp_b, primary_qb, find_prefix(hann1_pfx, o1));
                                if (ok0 && ok1) prefetch_probe_pair(pair_exp_a, pair_exp_b, 0);
                            }
                        }
                        for (int k = 0; k < n_hann; ++k) {
                            int const o = ord_scores[static_cast<size_t>(k)].second;
                            if (o > 0 && static_cast<int>(hann1_q.size()) >= o) {
                                std::vector<int32_t> hq(hann1_q.begin(), hann1_q.begin() + o);
                                try_parcor(hq, 1u, primary_qb, 0, nullptr, find_prefix(hann1_pfx, o));
                            }
                        }
                    }
                }
            }
        }

        // At preset >= 2, test fine PARCOR grids (1 & 2) from cached closed-loop Burg at the winning order only.
        if (!fast_screen && preset >= 2 && RX(NOFINE, 0) == 0 && !best_is_direct && !best_q.empty()) {
            int const win_o = static_cast<int>(best_q.size());
            if (win_o > 0) {
                bool const want1 = (best_grid != 1u && win_o <= static_cast<int>(burg_q1.size()));
                bool const want2 =
                    (best_grid != 2u && (preset >= 3 || win_o <= 64) && win_o <= static_cast<int>(burg_q2.size()));
                if (want1 && want2) {
                    std::vector<int32_t> q1(burg_q1.begin(), burg_q1.begin() + win_o);
                    std::vector<int32_t> q2(burg_q2.begin(), burg_q2.begin() + win_o);
                    bool const ok1 = try_expand_parcor_levinson_with_prefix(q1, 1u, pos == 0, pair_exp_a, 15, nullptr);
                    bool const ok2 = try_expand_parcor_levinson_with_prefix(q2, 2u, pos == 0, pair_exp_b, 15, nullptr);
                    if (ok1 && ok2) prefetch_probe_pair(pair_exp_a, pair_exp_b, 0);
                    if (ok1) try_parcor(q1, 1u, 15, 0, nullptr, nullptr, &pair_exp_a);
                    if (ok2) try_parcor(q2, 2u, 15, 0, nullptr, nullptr, &pair_exp_b);
                } else {
                    if (want1) {
                        std::vector<int32_t> q1(burg_q1.begin(), burg_q1.begin() + win_o);
                        try_parcor(q1, 1u, 15, 0);
                    }
                    if (want2) {
                        std::vector<int32_t> q2(burg_q2.begin(), burg_q2.begin() + win_o);
                        try_parcor(q2, 2u, 15, 0);
                    }
                }
            }
        }

        // Exact Covariance Cholesky IRLS-L1 Estimator (direct Q15 + Levinson step-down PARCOR Q15).
        if (!fast_screen && preset >= 2 && RX(NOCOV, 0) == 0 && est_len >= 64 && max_order >= 4) {
            int const win_o = best_is_direct ? static_cast<int>(best_c_direct.size()) : static_cast<int>(best_q.size());
            int const cov_win_limit = (preset >= 4) ? max_order : 48;
            if (win_o <= cov_win_limit) {
                int const max_cov = (preset >= 3) ? 32 : 24;
                size_t const max_cov_orders = (preset >= 4) ? size_t{5} : size_t{2};
                std::vector<int> cov_orders;
                auto add_co = [&](int co) {
                    if (cov_orders.size() < max_cov_orders && co >= 4 && co <= max_cov && co <= max_order &&
                        est_len > co + 24 && std::find(cov_orders.begin(), cov_orders.end(), co) == cov_orders.end()) {
                        cov_orders.push_back(co);
                    }
                };
                if (win_o >= 4) add_co(std::min(win_o, max_cov));
                add_co(16);
                if (preset >= 3) {
                    add_co(24);
                    add_co(32);
                }
                if (preset >= 4) {
                    add_co(12);
                }
                int const irls_passes = (preset >= 4 && cfg.max_compression) ? 2 : 1;
                std::vector<double> c_lag, c_lag_p1, k_vec;
                auto eval_cov_c_lag = [&](int co, const std::vector<double> &cl) {
                    std::vector<int32_t> c_q15(static_cast<size_t>(co));
                    for (int j = 0; j < co; ++j) {
                        long long const v = std::llround(cl[static_cast<size_t>(j)] * 32768.0);
                        c_q15[static_cast<size_t>(j)] = static_cast<int32_t>(std::clamp(v, -524287LL, 524287LL));
                    }
                    if (direct_to_parcor(cl, k_vec)) {
                        std::vector<int32_t> q_cov0(static_cast<size_t>(co));
                        std::vector<int32_t> q_cov1(static_cast<size_t>(co));
                        for (int m = 0; m < co; ++m) {
                            q_cov0[static_cast<size_t>(m)] = quant_parcor_code(m, k_vec[static_cast<size_t>(m)], 0u);
                            q_cov1[static_cast<size_t>(m)] = quant_parcor_code(m, k_vec[static_cast<size_t>(m)], 1u);
                        }
                        expand_direct_lpc_q15(c_q15, pair_exp_a);
                        bool const ok0 =
                            try_expand_parcor_levinson_with_prefix(q_cov0, 0u, pos == 0, pair_exp_b, 15, nullptr);
                        if (pair_exp_a.order > 0 && ok0) prefetch_probe_pair(pair_exp_a, pair_exp_b, 0);
                        try_direct_q15(c_q15, 0, &pair_exp_a);
                        if (ok0) try_parcor(q_cov0, 0u, 15, 0, nullptr, nullptr, &pair_exp_b);

                        bool const ok1 =
                            try_expand_parcor_levinson_with_prefix(q_cov1, 1u, pos == 0, pair_exp_a, 15, nullptr);
                        if (co >= 12) {
                            std::vector<int32_t> q_cov3(static_cast<size_t>(co));
                            for (int m = 0; m < co; ++m) {
                                q_cov3[static_cast<size_t>(m)] =
                                    quant_parcor_code(m, k_vec[static_cast<size_t>(m)], 3u);
                            }
                            bool const ok3 =
                                try_expand_parcor_levinson_with_prefix(q_cov3, 3u, pos == 0, pair_exp_b, 15, nullptr);
                            if (ok1 && ok3) prefetch_probe_pair(pair_exp_a, pair_exp_b, 0);
                            if (ok1) try_parcor(q_cov1, 1u, 15, 0, nullptr, nullptr, &pair_exp_a);
                            if (ok3) try_parcor(q_cov3, 3u, 15, 0, nullptr, nullptr, &pair_exp_b);
                        } else if (ok1) {
                            try_parcor(q_cov1, 1u, 15, 0, nullptr, nullptr, &pair_exp_a);
                        }
                        return;
                    }
                    try_direct_q15(c_q15, 0);
                };
                for (int co : cov_orders) {
                    if (!compute_cov_irls_lpc(est_x, est_len, co, irls_passes, c_lag,
                                              (irls_passes == 2) ? &c_lag_p1 : nullptr)) {
                        continue;
                    }
                    if (irls_passes == 2 && !c_lag_p1.empty()) {
                        eval_cov_c_lag(co, c_lag_p1);
                    }
                    eval_cov_c_lag(co, c_lag);
                }
            }
        }

        // Regressor de-dithering & 24-bit scaling search (dshift in 1..12):
        // Strips uncorrelated TPDF dither / ADC thermal LSBs while preserving 1-LSB interpolation.
        if (!fast_screen && preset >= 2 && RX(NODSH, 0) == 0 && !best_is_direct && static_cast<int>(best_q.size()) >= 12) {
            int64_t peak = 0;
            for (int i = 0; i < est_len; ++i) peak = std::max(peak, std::abs(est_x[i]));
            if (peak >= 1024LL) {
                // Snapshot before try_parcor mutates best_q.
                // NOLINTNEXTLINE(performance-unnecessary-copy-initialization)
                const std::vector<int32_t> seed_q = best_q;
                uint8_t const seed_grid = best_grid;
                int const seed_qb = best_qbits;
                double const pre_dsh_best_j = best_j;

                ExpandedLpc seed_exp{};
                bool const seed_ok =
                    try_expand_parcor_levinson_with_prefix(seed_q, seed_grid, pos == 0, seed_exp, seed_qb, nullptr);
                if (seed_ok) {
                    std::vector<int> cand_dsh;
                    if ((peak >> 1) >= 256LL) {
                        double j_d1 = std::numeric_limits<double>::infinity();
                        try_parcor(seed_q, seed_grid, seed_qb, 1, &j_d1, nullptr, &seed_exp);
                        if (peak > 32767LL || j_d1 <= pre_dsh_best_j + (use_probe ? (32.0 * probe.scale) : 32.0)) {
                            cand_dsh = {2, 3, 4};
                        }
                    }
                    if (peak > 32767LL) {
                        int const hi_dsh =
                            std::clamp(static_cast<int>(std::bit_width(static_cast<uint64_t>(peak))) - 14, 1, 12);
                        for (int dsh : cand_dsh) {
                            if ((peak >> dsh) < 256LL) continue;
                            try_parcor(seed_q, seed_grid, seed_qb, dsh, nullptr, nullptr, &seed_exp);
                        }
                        cand_dsh.clear();
                        if (hi_dsh - 1 >= 5 && (peak >> (hi_dsh - 1)) >= 256LL) {
                            try_parcor(seed_q, seed_grid, seed_qb, hi_dsh - 1, nullptr, nullptr, &seed_exp);
                        }
                        if (hi_dsh != 1 && (peak >> hi_dsh) >= 256LL) {
                            double const prev_b = best_j;
                            try_parcor(seed_q, seed_grid, seed_qb, hi_dsh, nullptr, nullptr, &seed_exp);
                            if (best_j < prev_b && hi_dsh + 1 <= 12 && (peak >> (hi_dsh + 1)) >= 256LL) {
                                try_parcor(seed_q, seed_grid, seed_qb, hi_dsh + 1, nullptr, nullptr, &seed_exp);
                            }
                        }
                    } else {
                        for (int dsh : cand_dsh) {
                            if ((peak >> dsh) < 256LL) continue;
                            try_parcor(seed_q, seed_grid, seed_qb, dsh, nullptr, nullptr, &seed_exp);
                        }
                    }
                }
                if (best_dshift > 0 && !best_is_direct) {
                    int const win_ord = static_cast<int>(best_q.size());
                    std::vector<int64_t> sh_x(static_cast<size_t>(est_len));
                    for (int i = 0; i < est_len; ++i) sh_x[static_cast<size_t>(i)] = est_x[i] >> best_dshift;
                    std::vector<int32_t> q_yw3;
                    compute_windowed_parcor(sh_x.data(), est_len, win_ord, 0, 3u, q_yw3);
                    std::vector<int32_t> q_sh0, q_sh1;
                    if (preset == 3) {
                        std::array<uint8_t, 2> const sh_grids{0u, 3u};
                        std::vector<std::vector<int32_t>> q_sh;
                        uint8_t const sh_drv = (best_grid == 3u) ? uint8_t{3u} : uint8_t{0u};
                        compute_closed_loop_burg_multi(sh_x.data(), est_len, win_ord, sh_drv, sh_grids, nullptr, q_sh,
                                                       nullptr, nullptr);
                        q_sh0 = std::move(q_sh[0]);
                        q_sh1 = std::move(q_sh[1]);
                    } else {
                        compute_closed_loop_burg(sh_x.data(), est_len, win_ord, 0u, nullptr, q_sh0, nullptr, nullptr);
                        compute_closed_loop_burg(sh_x.data(), est_len, win_ord, 3u, nullptr, q_sh1, nullptr, nullptr);
                    }
                    {
                        bool const oky =
                            try_expand_parcor_levinson_with_prefix(q_yw3, 3u, pos == 0, pair_exp_a, seed_qb, nullptr);
                        bool const ok0 =
                            try_expand_parcor_levinson_with_prefix(q_sh0, 0u, pos == 0, pair_exp_b, seed_qb, nullptr);
                        if (oky && ok0) prefetch_probe_pair(pair_exp_a, pair_exp_b, best_dshift);
                        if (oky) try_parcor(q_yw3, 3u, seed_qb, best_dshift, nullptr, nullptr, &pair_exp_a);
                        if (ok0) try_parcor(q_sh0, 0u, seed_qb, best_dshift, nullptr, nullptr, &pair_exp_b);
                        try_parcor(q_sh1, 3u, seed_qb, best_dshift);
                    }
                }
            }
        }

        if (use_probe) {
            best_q.clear();
            best_c_direct.clear();
            best_is_direct = false;
            best_qbits = 13;
            best_grid = 0u;
            best_dshift = 0;
            best_j = sf_res_bits(best_e1.data()) + 8.0;
            double const shortlist_gate = ((preset >= 4) ? 128.0 : ((preset == 3) ? 48.0 : 64.0)) * probe.scale;
            auto consider_short_sc = [&](const LpcShortCand &sc, int order, double hdr_bits, bool ok_eval,
                                         double res_bits) {
                if (!ok_eval) return;
                double const j = res_bits + hdr_bits + tap_weight * static_cast<double>(order);
                if (j < best_j) {
                    best_j = j;
                    best_is_direct = sc.is_direct;
                    if (sc.is_direct) {
                        best_c_direct = sc.coeff;
                        best_q.clear();
                    } else {
                        best_q = sc.coeff;
                        best_c_direct.clear();
                    }
                    best_qbits = sc.qbits;
                    best_grid = sc.grid;
                    best_dshift = sc.dsh;
                }
            };
            auto expand_short_sc = [&](const LpcShortCand &sc, ExpandedLpc &dst, double &hdr_bits_out) -> bool {
                hdr_bits_out = sc.dsh > 0 ? 8.0 : 0.0;
                if (sc.is_direct) {
                    expand_direct_lpc_q15(sc.coeff, dst);
                    if (dst.order <= 0) return false;
                    hdr_bits_out += static_cast<double>(estimate_direct_lpc_pack_bits(sc.coeff));
                } else {
                    if (!try_expand_parcor_levinson(sc.coeff, sc.grid, pos == 0, dst, sc.qbits)) return false;
                    hdr_bits_out += static_cast<double>(estimate_parcor_pack_bits(sc.coeff, sc.grid));
                }
                return true;
            };
            size_t n_act = 0;
            for (; n_act < shortlist.size(); ++n_act) {
                if (n_act >= 2u && shortlist[n_act].probe_j > shortlist[0].probe_j + shortlist_gate) break;
            }
            std::vector<ExpandedLpc> exps(n_act);
            std::vector<double> hdrs(n_act, 0.0);
            std::vector<uint8_t> ex_ok(n_act, 0u);
            std::vector<uint8_t> eval_ok(n_act, 0u);
            std::vector<double> eval_bits(n_act, 0.0);
            std::vector<uint8_t> done(n_act, 0u);
            for (size_t i = 0; i < n_act; ++i) {
                ex_ok[i] = expand_short_sc(shortlist[i], exps[i], hdrs[i]) ? 1u : 0u;
            }
            for (size_t i = 0; i < n_act; ++i) {
                if (ex_ok[i] == 0u || done[i] != 0u) continue;
                int const dsh_i = shortlist[i].dsh;
                int const ord_i = exps[i].order;
                int const pad_i = (ord_i + 15) & ~15;
                size_t partner = n_act;
                for (size_t j = i + 1u; j < n_act; ++j) {
                    if (ex_ok[j] != 0u && done[j] == 0u && shortlist[j].dsh == dsh_i &&
                        (((exps[j].order + 15) & ~15) == pad_i)) {
                        partner = j;
                        break;
                    }
                }
                if (partner == n_act) {
                    for (size_t j = i + 1u; j < n_act; ++j) {
                        if (ex_ok[j] == 0u || done[j] != 0u || shortlist[j].dsh != dsh_i) continue;
                        int const pmin = std::min(ord_i, exps[j].order);
                        int const pmax = std::max(ord_i, exps[j].order);
                        if (4 * pmin >= 3 * pmax) {
                            partner = j;
                            break;
                        }
                    }
                }
                if (partner < n_act) {
                    count_lpc_cand(static_cast<uint64_t>(len) * static_cast<uint64_t>(ord_i));
                    count_lpc_cand(static_cast<uint64_t>(len) * static_cast<uint64_t>(exps[partner].order));
                    bool ok0 = false, ok1 = false;
                    double bits0 = 0.0, bits1 = 0.0;
                    eval_expanded_lpc_fwd_full_bits_pair(full_x, pos, len, exps[i], exps[partner], dsh_i, clamp,
                                                         prep_for(dsh_i), ok0, bits0, ok1, bits1);
                    eval_ok[i] = ok0 ? 1u : 0u;
                    eval_bits[i] = bits0;
                    eval_ok[partner] = ok1 ? 1u : 0u;
                    eval_bits[partner] = bits1;
                    done[i] = 1u;
                    done[partner] = 1u;
                } else {
                    count_lpc_cand(static_cast<uint64_t>(len) * static_cast<uint64_t>(ord_i));
                    double bits0 = 0.0;
                    bool const ok0 = eval_expanded_lpc_fwd_full_bits(full_x, pos, len, exps[i], dsh_i, clamp,
                                                                     prep_for(dsh_i), bits0);
                    eval_ok[i] = ok0 ? 1u : 0u;
                    eval_bits[i] = bits0;
                    done[i] = 1u;
                }
            }
            for (size_t i = 0; i < n_act; ++i) {
                if (ex_ok[i] != 0u) {
                    consider_short_sc(shortlist[i], exps[i].order, hdrs[i], eval_ok[i] != 0u, eval_bits[i]);
                }
            }
        }
        bool const will_polish = (!fast_screen && preset >= 1 && !best_is_direct && !best_q.empty() && len >= 64);
        bool const defer_initial_e1 = will_polish && !use_ggd_cost;
        if ((!best_q.empty() || !best_c_direct.empty()) && !defer_initial_e1) {
            if (best_is_direct) {
                expand_direct_lpc_q15(best_c_direct, exp_lpc);
            } else {
                expand_parcor_levinson(best_q, best_grid, pos == 0, exp_lpc, best_qbits);
            }
            apply_expanded_lpc_fwd_at(full_x, pos, len, exp_lpc, best_dshift, clamp, best_e1.data(),
                                      prep_for(best_dshift));
        }

        // Coordinate-descent PARCOR polish (leading + dominant tail taps) + selective 4-tap group-width squeezing.
        if (!fast_screen && preset >= 1 && !best_is_direct && !best_q.empty()) {
            int const pol_taps =
                (preset <= 1 || RX(NOPOL, 0) != 0) ? 0 : ((preset == 2) ? 10 : ((preset == 3) ? 8 : (cfg.max_compression ? 32 : 20)));
            int const pol_passes = (RX(NOPOL, 0) != 0) ? 0 : ((preset >= 4 && cfg.max_compression) ? 2 : ((preset >= 2) ? 1 : 0));
            polish_parcor_codes(full_x, pos, len, best_q, best_grid, best_qbits, best_dshift, clamp, pol_taps,
                                pol_passes, use_ggd_cost, best_e1, best_j, tap_weight, prep_for(best_dshift),
                                defer_initial_e1);
        }

        int used_taps = 0;
        if (best_is_direct) {
            expand_direct_lpc_q15(best_c_direct, exp_lpc);
            used_taps = exp_lpc.order;
        } else {
            used_taps = static_cast<int>(best_q.size());
            while (used_taps > 0 && best_q[static_cast<size_t>(used_taps - 1)] == 0) --used_taps;
        }
        std::vector<int64_t> cur_res = std::move(best_e1);
        double cur_res_bits = rans::estimate_residual_bits(cur_res.data(), len);

        // Stage 2: Long-Range Fractional-Delay Pitch Predictor (LTP, 3 taps).
        PitchParams ltp;
        std::vector<double> e1_autocorr;
        if (!fast_screen && cfg.enable_pitch && RX(NOLTP, 0) == 0 && preset >= 1 && len >= 160 &&
            (cfg.max_decode_taps == 0 || used_taps + 3 <= cfg.max_decode_taps)) {
            PitchParams cand_ltp;
            std::vector<int64_t> e2;
            if (fit_ltp_pitch(cur_res, preset, cand_ltp, e2, &e1_autocorr)) {
                double const e2_bits = rans::estimate_residual_bits(e2.data(), len);
                double const ltp_overhead = 64.0 + tap_weight * 3.0;
                if (e2_bits + ltp_overhead < cur_res_bits - 8.0) {
                    ltp = cand_ltp;
                    cur_res = std::move(e2);
                    cur_res_bits = e2_bits;
                    used_taps += 3;
                    e1_autocorr.clear();
                }
            }
        }

        // Stage 3: Greedy OMP Sparse Long-Lag LPC Augmentation (K <= 8 taps).
        SparseParams sparse;
        int max_sparse_k = (!fast_screen && preset >= 4)
                               ? 8
                               : ((!fast_screen && preset == 3) ? 6 : ((!fast_screen && preset == 2) ? 4 : 0));
        if (cfg.max_decode_taps > 0) {
            max_sparse_k = std::min(max_sparse_k, std::max(0, cfg.max_decode_taps - used_taps));
        }
        if (cfg.enable_sparse && RX(NOSP, 0) == 0 && max_sparse_k > 0 && len >= 384) {
            SparseParams cand_sp;
            std::vector<int64_t> e3;
            int const min_sp_lag = std::max(8, used_taps + 1);
            if (fit_sparse_lpc(cur_res, min_sp_lag, max_sparse_k, ltp, cand_sp, e3,
                               e1_autocorr.empty() ? nullptr : &e1_autocorr)) {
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

        uint8_t sf_flags = best_is_direct ? 0u : (best_grid & 0x03u);
        if (best_dshift > 0) sf_flags |= 0x04u;
        if (ltp.active) sf_flags |= 0x08u;
        if (!sparse.lags.empty()) sf_flags |= 0x10u;
        if (best_qbits == 15) sf_flags |= 0x20u;
        if (best_is_direct) sf_flags |= 0x40u;

        out.hdr_bytes.reserve(32u + (best_is_direct ? best_c_direct.size() * 2u : best_q.size()));
        out.hdr_bytes.push_back(sf_flags);
        if (best_dshift > 0) out.hdr_bytes.push_back(static_cast<uint8_t>(best_dshift));
        if (best_is_direct) {
            pack_direct_lpc_q15(best_c_direct, out.hdr_bytes);
        } else {
            pack_parcor_codes(best_q, best_grid, out.hdr_bytes);
        }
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

    size_t parse_subframe_params(std::span<const uint8_t> data, size_t off, int pos, int len,
                                 DecodedSubframeParams &p) {
        ByteReader r(data);
        r.seek(off, "TAK-X truncated subframe header");
        uint8_t const sf_flags = r.read_u8("TAK-X truncated subframe header");
        p.grid_mode = sf_flags & 0x03u;
        bool const has_dsh = (sf_flags & 0x04u) != 0u;
        p.has_ltp = (sf_flags & 0x08u) != 0u;
        p.has_sparse = (sf_flags & 0x10u) != 0u;
        bool const is_q15 = (sf_flags & 0x20u) != 0u;
        bool const is_direct = (sf_flags & 0x40u) != 0u;
        if ((sf_flags & 0x80u) != 0u) throw std::runtime_error("TAK-X invalid subframe reserved flags");
        if (has_dsh) {
            p.dshift = static_cast<int>(r.read_u8("TAK-X truncated subframe dshift"));
            if (p.dshift <= 0 || p.dshift > 12) throw std::runtime_error("TAK-X invalid subframe dshift");
        } else {
            p.dshift = 0;
        }

        if (is_direct) {
            std::vector<int32_t> c_lag;
            r.seek(unpack_direct_lpc_q15(data, r.pos(), c_lag), "TAK-X truncated direct LPC payload");
            if (static_cast<int>(c_lag.size()) > pos + len) {
                throw std::runtime_error("TAK-X direct LPC order exceeds available subframe samples");
            }
            expand_direct_lpc_q15(c_lag, p.lpc);
        } else {
            std::vector<int32_t> q_codes;
            r.seek(unpack_parcor_codes(data, r.pos(), p.grid_mode, q_codes), "TAK-X truncated PARCOR payload");
            if (static_cast<int>(q_codes.size()) > pos + len) {
                throw std::runtime_error("TAK-X LPC order exceeds available subframe samples");
            }
            expand_parcor_levinson(q_codes, p.grid_mode, pos == 0, p.lpc, is_q15 ? 15 : 13);
        }

        if (p.has_ltp) {
            if (!r.has(8u)) throw std::runtime_error("TAK-X truncated LTP header");
            p.pitch_lag = r.read_u16_le("TAK-X truncated LTP header");
            if (p.pitch_lag < kMinPitchLag || p.pitch_lag > kMaxPitchLag || static_cast<int>(p.pitch_lag) + 1 >= len) {
                throw std::runtime_error("TAK-X invalid LTP pitch lag");
            }
            for (int j = 0; j < 3; ++j) {
                p.pitch_taps[static_cast<size_t>(j)] =
                    static_cast<int64_t>(r.read_i16_le("TAK-X truncated LTP header"));
            }
        }

        if (p.has_sparse) {
            p.k_sparse = static_cast<int>(r.read_u8("TAK-X truncated sparse count"));
            if (p.k_sparse <= 0 || p.k_sparse > kMaxSparseTaps) {
                throw std::runtime_error("TAK-X invalid sparse tap count");
            }
            if (!r.has(static_cast<size_t>(p.k_sparse) * 4u)) {
                throw std::runtime_error("TAK-X truncated sparse taps");
            }
            for (int k = 0; k < p.k_sparse; ++k) {
                p.sp_lags[static_cast<size_t>(k)] = r.read_u16_le("TAK-X truncated sparse taps");
                p.sp_taps[static_cast<size_t>(k)] = static_cast<int64_t>(r.read_i16_le("TAK-X truncated sparse taps"));
                if (p.sp_lags[static_cast<size_t>(k)] == 0 || p.sp_lags[static_cast<size_t>(k)] > kMaxSparseLag) {
                    throw std::runtime_error("TAK-X invalid sparse lag");
                }
            }
        }
        return r.pos();
    }

    void invert_subframe_predictor(int64_t *full_dst, int pos, int len, const DecodedSubframeParams &p,
                                   const RangeClamp &clamp) {
        int64_t *sf = full_dst + pos;

        if (p.has_sparse) {
            for (int i = 0; i < len; ++i) {
                int64_t sum = 512LL;
                for (int k = 0; k < p.k_sparse; ++k) {
                    int const d = static_cast<int>(p.sp_lags[static_cast<size_t>(k)]);
                    if (i >= d) sum += p.sp_taps[static_cast<size_t>(k)] * sf[i - d];
                }
                int64_t const v = sf[i] + (sum >> 10);
                if (exceeds_safety_limit(v, kSampleSafetyLimit)) throw std::runtime_error("TAK-X sparse IIR overflow");
                sf[i] = v;
            }
        }

        if (p.has_ltp) {
            int const lag = static_cast<int>(p.pitch_lag);
            int64_t const p0 = p.pitch_taps[0], p1 = p.pitch_taps[1], p2 = p.pitch_taps[2];
            for (int i = lag + 1; i < len; ++i) {
                int64_t const pred = (p0 * sf[i - lag + 1] + p1 * sf[i - lag] + p2 * sf[i - lag - 1] + 512LL) >> 10;
                int64_t const v = sf[i] + pred;
                if (exceeds_safety_limit(v, kSampleSafetyLimit)) throw std::runtime_error("TAK-X LTP IIR overflow");
                sf[i] = v;
            }
        }

        int const P = p.lpc.order;
        int const qbits = p.lpc.qbits;
        int const dshift = p.dshift;
        int const rshift = qbits - dshift;
        int64_t const bias = lpc_round_bias(qbits, dshift);
        bool const has_clamp = clamp.active;

        if (P > 0) {
            int k = 0;
            if (pos < P) {
                int const warm_end = std::min(len, P - pos);
                for (; k < warm_end; ++k) {
                    int const gi = pos + k;
                    int64_t v = full_dst[gi];
                    if (gi == 0) {
                        // exact sample 0
                    } else if (gi < p.lpc.prog_len) {
                        Int128 sum(bias);
                        const int32_t *pr = p.lpc.prog_rev_row(gi);
                        for (int j = 0; j < gi; ++j) {
                            sum.add_mul(static_cast<int64_t>(pr[j]), full_dst[j] >> dshift);
                        }
                        v = has_clamp ? lpc_finish_sample_i128<true>(v, sum, rshift, clamp,
                                                                     "TAK-X progressive LPC IIR overflow")
                                      : lpc_finish_sample_i128<false>(v, sum, rshift, clamp,
                                                                      "TAK-X progressive LPC IIR overflow");
                    } else {
                        int64_t pred = full_dst[gi - 1];
                        if (has_clamp) pred = std::clamp(pred, clamp.lo, clamp.hi);
                        v += pred;
                    }
                    if (exceeds_safety_limit(v, kSampleSafetyLimit))
                        throw std::runtime_error("TAK-X progressive LPC IIR overflow");
                    full_dst[gi] = v;
                }
            }

            int const start_gi = pos + k;
            int const end_gi = pos + len;
            if (start_gi < end_gi) {
                if (P <= 4) {
                    if (has_clamp) {
                        lpc_inv_small_ord<true>(full_dst, start_gi, end_gi, p.lpc.c_rev32.data(), P, qbits, dshift,
                                                clamp);
                    } else {
                        lpc_inv_small_ord<false>(full_dst, start_gi, end_gi, p.lpc.c_rev32.data(), P, qbits, dshift,
                                                 clamp);
                    }
                    return;
                }
#if TAK_X86_SIMD
                if (takx::simd::cpu_supports_avx2()) {
                    if (has_clamp) {
                        if (p.lpc.fits_i16 &&
                            lpc_inv_i16_avx2<true>(full_dst, start_gi, end_gi, p.lpc, qbits, dshift, clamp)) {
                            return;
                        }
                        if (lpc_inv_i32_avx2<true>(full_dst, start_gi, end_gi, p.lpc, qbits, dshift, clamp)) {
                            return;
                        }
                    } else {
                        if (p.lpc.fits_i16 &&
                            lpc_inv_i16_avx2<false>(full_dst, start_gi, end_gi, p.lpc, qbits, dshift, clamp)) {
                            return;
                        }
                        if (lpc_inv_i32_avx2<false>(full_dst, start_gi, end_gi, p.lpc, qbits, dshift, clamp)) {
                            return;
                        }
                    }
                }
#elif TAK_ARM_NEON
                if (!takx::simd::simd_disabled()) {
                    if (has_clamp) {
                        if (p.lpc.fits_i16 &&
                            lpc_inv_i16_neon<true>(full_dst, start_gi, end_gi, p.lpc, qbits, dshift, clamp)) {
                            return;
                        }
                        if (lpc_inv_i32_neon<true>(full_dst, start_gi, end_gi, p.lpc, qbits, dshift, clamp)) {
                            return;
                        }
                    } else {
                        if (p.lpc.fits_i16 &&
                            lpc_inv_i16_neon<false>(full_dst, start_gi, end_gi, p.lpc, qbits, dshift, clamp)) {
                            return;
                        }
                        if (lpc_inv_i32_neon<false>(full_dst, start_gi, end_gi, p.lpc, qbits, dshift, clamp)) {
                            return;
                        }
                    }
                }
#endif
                const int32_t *cr = p.lpc.c_rev32.data();
                for (int gi = start_gi; gi < end_gi; ++gi) {
                    Int128 sum(bias);
                    const int64_t *xp = full_dst + (gi - P);
                    for (int j = 0; j < P; ++j) {
                        sum.add_mul(static_cast<int64_t>(cr[j]), xp[j] >> dshift);
                    }
                    full_dst[gi] = has_clamp ? lpc_finish_sample_i128<true>(full_dst[gi], sum, rshift, clamp)
                                             : lpc_finish_sample_i128<false>(full_dst[gi], sum, rshift, clamp);
                }
            }
        }
    }

    namespace {
        constexpr int kDpOrdConst = 48;
        constexpr double kDpBitsPerTap = 7.0;
        constexpr double kDpLn2 = 0.6931471805599453;

#if TAK_X86_SIMD
#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void dp_pref_bulk_avx2(const double *xd, int i_start, int i_end,
                               std::array<double, kDpOrdConst + 1> &acc) noexcept {
            constexpr int kVecs = kDpOrdConst / 4; // 12 vectors covering lags 0..47
            alignas(32) double init_tmp[4];
            __m256d vacc[kVecs];
            for (size_t g = 0; g < static_cast<size_t>(kVecs); ++g) {
                size_t const lag0 = g * size_t{4};
                init_tmp[0] = acc[lag0 + size_t{3}];
                init_tmp[1] = acc[lag0 + size_t{2}];
                init_tmp[2] = acc[lag0 + size_t{1}];
                init_tmp[3] = acc[lag0];
                vacc[g] = _mm256_load_pd(init_tmp);
            }
            double acc48 = acc[kDpOrdConst];
            for (int i = i_start; i < i_end; ++i) {
                double const x_s = xd[i];
                __m256d const xi = _mm256_set1_pd(x_s);
                for (ptrdiff_t g = 0; g < static_cast<ptrdiff_t>(kVecs); ++g) {
                    __m256d const xj = _mm256_loadu_pd(xd + i - (g * ptrdiff_t{4}) - ptrdiff_t{3});
                    vacc[g] = _mm256_add_pd(vacc[g], _mm256_mul_pd(xi, xj));
                }
                acc48 += x_s * xd[i - kDpOrdConst];
            }
            for (size_t g = 0; g < static_cast<size_t>(kVecs); ++g) {
                _mm256_store_pd(init_tmp, vacc[g]);
                size_t const lag0 = g * size_t{4};
                acc[lag0] = init_tmp[3];
                acc[lag0 + size_t{1}] = init_tmp[2];
                acc[lag0 + size_t{2}] = init_tmp[1];
                acc[lag0 + size_t{3}] = init_tmp[0];
            }
            acc[kDpOrdConst] = acc48;
        }

#if defined(__clang__) || defined(__GNUC__)
        __attribute__((target("avx2")))
#endif
        void dp_interval_cost_x4_avx2(const std::array<double, kDpOrdConst + 1> *pref_r,
                                      const std::array<double, kDpOrdConst + 1> *border_r, const int *bounds,
                                      const int *pair_a, const int *pair_b, double *out_costs) noexcept {
            alignas(32) double len_arr[4];
            alignas(32) double step_pen_arr[4];
            __m256d rv[kDpOrdConst + 1];
            const double *pa_ptr[4];
            const double *pb_ptr[4];
            const double *br_ptr[4];
            int active_mask = 0;
            bool valid[4] = {true, true, true, true};
            alignas(32) double r0_arr[4];
            alignas(32) double act_arr[4];

            for (int l = 0; l < 4; ++l) {
                int const a = pair_a[l];
                int const b = pair_b[l];
                int const len = bounds[b] - bounds[a];
                len_arr[l] = static_cast<double>(len);
                step_pen_arr[l] = 1.0 + (2.0 * kDpBitsPerTap * kDpLn2) / len_arr[l];
                pa_ptr[l] = pref_r[a].data();
                pb_ptr[l] = pref_r[b].data();
                br_ptr[l] = border_r[a].data();
                double const r0 = pb_ptr[l][0] - pa_ptr[l][0] - br_ptr[l][0];
                if (r0 <= 1e-6) {
                    valid[l] = false;
                    r0_arr[l] = 1.0;
                    act_arr[l] = 0.0;
                } else {
                    r0_arr[l] = r0 * 1.0001;
                    act_arr[l] = std::bit_cast<double>(~uint64_t{0});
                    active_mask |= (1 << l);
                }
            }
            __m256d active_v = _mm256_load_pd(act_arr);
            rv[0] = _mm256_load_pd(r0_arr);
            for (int lag = 1; lag <= kDpOrdConst; lag += 4) {
                if (lag + 3 <= kDpOrdConst) {
                    __m256d const d0 =
                        _mm256_sub_pd(_mm256_sub_pd(_mm256_loadu_pd(pb_ptr[0] + lag), _mm256_loadu_pd(pa_ptr[0] + lag)),
                                      _mm256_loadu_pd(br_ptr[0] + lag));
                    __m256d const d1 =
                        _mm256_sub_pd(_mm256_sub_pd(_mm256_loadu_pd(pb_ptr[1] + lag), _mm256_loadu_pd(pa_ptr[1] + lag)),
                                      _mm256_loadu_pd(br_ptr[1] + lag));
                    __m256d const d2 =
                        _mm256_sub_pd(_mm256_sub_pd(_mm256_loadu_pd(pb_ptr[2] + lag), _mm256_loadu_pd(pa_ptr[2] + lag)),
                                      _mm256_loadu_pd(br_ptr[2] + lag));
                    __m256d const d3 =
                        _mm256_sub_pd(_mm256_sub_pd(_mm256_loadu_pd(pb_ptr[3] + lag), _mm256_loadu_pd(pa_ptr[3] + lag)),
                                      _mm256_loadu_pd(br_ptr[3] + lag));
                    __m256d const t0 = _mm256_unpacklo_pd(d0, d1);
                    __m256d const t1 = _mm256_unpackhi_pd(d0, d1);
                    __m256d const t2 = _mm256_unpacklo_pd(d2, d3);
                    __m256d const t3 = _mm256_unpackhi_pd(d2, d3);
                    rv[lag + 0] = _mm256_and_pd(active_v, _mm256_permute2f128_pd(t0, t2, 0x20));
                    rv[lag + 1] = _mm256_and_pd(active_v, _mm256_permute2f128_pd(t1, t3, 0x20));
                    rv[lag + 2] = _mm256_and_pd(active_v, _mm256_permute2f128_pd(t0, t2, 0x31));
                    rv[lag + 3] = _mm256_and_pd(active_v, _mm256_permute2f128_pd(t1, t3, 0x31));
                } else {
                    for (int lg = lag; lg <= kDpOrdConst; ++lg) {
                        __m256d const v = _mm256_set_pd(pb_ptr[3][lg] - pa_ptr[3][lg] - br_ptr[3][lg],
                                                        pb_ptr[2][lg] - pa_ptr[2][lg] - br_ptr[2][lg],
                                                        pb_ptr[1][lg] - pa_ptr[1][lg] - br_ptr[1][lg],
                                                        pb_ptr[0][lg] - pa_ptr[0][lg] - br_ptr[0][lg]);
                        rv[lg] = _mm256_and_pd(active_v, v);
                    }
                }
            }

            alignas(32) double best_E[4];
            alignas(32) double best_m_d[4] = {0.0, 0.0, 0.0, 0.0};
            __m256d v_best_score = rv[0];
            __m256d v_best_E = rv[0];
            __m256d v_best_m = _mm256_setzero_pd();

            if (active_mask != 0) {
                __m256d const one = _mm256_set1_pd(1.0);
                __m256d const v_eps = _mm256_set1_pd(1e-12);
                __m256d const v_klim = _mm256_set1_pd(0.99999);
                __m256d const v_neg0 = _mm256_set1_pd(-0.0);
                __m256d const step_pen_v = _mm256_load_pd(step_pen_arr);
                __m256d E = rv[0];
                __m256d pen_scale = one;
                __m256d ar[kDpOrdConst + 1];

                for (int m = 1; m <= kDpOrdConst; ++m) {
                    __m256d acc = rv[m];
                    for (int j = 1; j < m; ++j) {
                        acc = _mm256_add_pd(acc, _mm256_mul_pd(ar[j], rv[m - j]));
                    }
                    __m256d const e_ok = _mm256_cmp_pd(E, v_eps, _CMP_GT_OQ);
                    __m256d const kv_raw = _mm256_div_pd(_mm256_xor_pd(acc, v_neg0), E);
                    __m256d const k_ok = _mm256_cmp_pd(_mm256_andnot_pd(v_neg0, kv_raw), v_klim, _CMP_LT_OQ);
                    active_v = _mm256_and_pd(active_v, _mm256_and_pd(e_ok, k_ok));
                    if (_mm256_movemask_pd(active_v) == 0) break;
                    __m256d const kv = _mm256_and_pd(kv_raw, active_v);
                    int const half = (m - 1) / 2;
                    for (int j = 1; j <= half; ++j) {
                        __m256d const aj = ar[j];
                        __m256d const am = ar[m - j];
                        ar[j] = _mm256_add_pd(aj, _mm256_mul_pd(kv, am));
                        ar[m - j] = _mm256_add_pd(am, _mm256_mul_pd(kv, aj));
                    }
                    if ((m & 1) == 0) {
                        __m256d const amid = ar[m / 2];
                        ar[m / 2] = _mm256_add_pd(amid, _mm256_mul_pd(kv, amid));
                    }
                    ar[m] = kv;
                    E = _mm256_mul_pd(E, _mm256_sub_pd(one, _mm256_mul_pd(kv, kv)));
                    pen_scale = _mm256_mul_pd(pen_scale, step_pen_v);
                    __m256d const score = _mm256_mul_pd(E, pen_scale);
                    __m256d const better = _mm256_and_pd(active_v, _mm256_cmp_pd(score, v_best_score, _CMP_LT_OQ));
                    v_best_score = _mm256_blendv_pd(v_best_score, score, better);
                    v_best_E = _mm256_blendv_pd(v_best_E, E, better);
                    v_best_m = _mm256_blendv_pd(v_best_m, _mm256_set1_pd(static_cast<double>(m)), better);
                }
            }
            _mm256_store_pd(best_E, v_best_E);
            _mm256_store_pd(best_m_d, v_best_m);

            for (int l = 0; l < 4; ++l) {
                if (!valid[l]) {
                    out_costs[l] = 8.0;
                    continue;
                }
                double const var = std::max(0.25, best_E[l] / len_arr[l]);
                double const bps = std::max(0.5, 0.5 * takx::det::det_log2(var) + 2.05);
                out_costs[l] = len_arr[l] * bps + kDpBitsPerTap * best_m_d[l];
            }
        }
#elif TAK_ARM_NEON
        void dp_pref_bulk_neon(const double *xd, int i_start, int i_end,
                               std::array<double, kDpOrdConst + 1> &acc) noexcept {
            constexpr int kVecs = kDpOrdConst / 2; // 24 vectors covering lags 0..47
            alignas(16) double init_tmp[2];
            float64x2_t vacc[kVecs];
            for (size_t g = 0; g < static_cast<size_t>(kVecs); ++g) {
                size_t const lag0 = g * size_t{2};
                init_tmp[0] = acc[lag0 + size_t{1}];
                init_tmp[1] = acc[lag0];
                vacc[g] = vld1q_f64(init_tmp);
            }
            double acc48 = acc[kDpOrdConst];
            for (int i = i_start; i < i_end; ++i) {
                double const x_s = xd[i];
                float64x2_t const xi = vdupq_n_f64(x_s);
                for (ptrdiff_t g = 0; g < static_cast<ptrdiff_t>(kVecs); ++g) {
                    float64x2_t const xj = vld1q_f64(xd + i - (g * ptrdiff_t{2}) - ptrdiff_t{1});
                    vacc[g] = vaddq_f64(vacc[g], vmulq_f64(xi, xj));
                }
                acc48 += x_s * xd[i - kDpOrdConst];
            }
            for (size_t g = 0; g < static_cast<size_t>(kVecs); ++g) {
                vst1q_f64(init_tmp, vacc[g]);
                size_t const lag0 = g * size_t{2};
                acc[lag0] = init_tmp[1];
                acc[lag0 + size_t{1}] = init_tmp[0];
            }
            acc[kDpOrdConst] = acc48;
        }

        void dp_interval_cost_x2_neon(const std::array<double, kDpOrdConst + 1> *pref_r,
                                      const std::array<double, kDpOrdConst + 1> *border_r, const int *bounds,
                                      const int *pair_a, const int *pair_b, double *out_costs) noexcept {
            alignas(16) double r_buf[kDpOrdConst + 1][2];
            alignas(16) double len_arr[2];
            alignas(16) double step_pen_arr[2];
            alignas(16) double best_score[2];
            alignas(16) double best_E[2];
            int best_m[2] = {0, 0};
            bool valid[2] = {true, true};
            int active_mask = 0;

            for (int l = 0; l < 2; ++l) {
                int const a = pair_a[l];
                int const b = pair_b[l];
                int const len = bounds[b] - bounds[a];
                len_arr[l] = static_cast<double>(len);
                step_pen_arr[l] = 1.0 + (2.0 * kDpBitsPerTap * kDpLn2) / len_arr[l];
                for (int lag = 0; lag <= kDpOrdConst; ++lag) {
                    r_buf[lag][l] = pref_r[b][static_cast<size_t>(lag)] - pref_r[a][static_cast<size_t>(lag)] -
                                    border_r[a][static_cast<size_t>(lag)];
                }
                if (r_buf[0][l] <= 1e-6) {
                    valid[l] = false;
                    r_buf[0][l] = 1.0;
                    for (int lag = 1; lag <= kDpOrdConst; ++lag) r_buf[lag][l] = 0.0;
                } else {
                    r_buf[0][l] *= 1.0001;
                    active_mask |= (1 << l);
                }
                best_score[l] = r_buf[0][l];
                best_E[l] = r_buf[0][l];
            }

            if (active_mask != 0) {
                float64x2_t const one = vdupq_n_f64(1.0);
                float64x2_t const step_pen_v = vld1q_f64(step_pen_arr);
                float64x2_t E = vld1q_f64(r_buf[0]);
                float64x2_t pen_scale = one;
                float64x2_t rv[kDpOrdConst + 1];
                float64x2_t ar[kDpOrdConst + 1];
                for (int lag = 0; lag <= kDpOrdConst; ++lag) rv[lag] = vld1q_f64(r_buf[lag]);
                alignas(16) double acc_arr[2];
                alignas(16) double E_arr[2];
                alignas(16) double k_arr[2];
                alignas(16) double sc_arr[2];

                for (int m = 1; m <= kDpOrdConst; ++m) {
                    if (active_mask == 0) break;
                    float64x2_t acc = rv[m];
                    for (int j = 1; j < m; ++j) {
                        acc = vaddq_f64(acc, vmulq_f64(ar[j], rv[m - j]));
                    }
                    vst1q_f64(acc_arr, acc);
                    vst1q_f64(E_arr, E);
                    for (int l = 0; l < 2; ++l) {
                        if ((active_mask & (1 << l)) == 0) {
                            k_arr[l] = 0.0;
                            continue;
                        }
                        if (E_arr[l] <= 1e-12) {
                            active_mask &= ~(1 << l);
                            k_arr[l] = 0.0;
                            continue;
                        }
                        double const kl = -acc_arr[l] / E_arr[l];
                        if (!std::isfinite(kl) || std::abs(kl) >= 0.99999) {
                            active_mask &= ~(1 << l);
                            k_arr[l] = 0.0;
                            continue;
                        }
                        k_arr[l] = kl;
                    }
                    if (active_mask == 0) break;
                    float64x2_t const kv = vld1q_f64(k_arr);
                    int const half = (m - 1) / 2;
                    for (int j = 1; j <= half; ++j) {
                        float64x2_t const aj = ar[j];
                        float64x2_t const am = ar[m - j];
                        ar[j] = vaddq_f64(aj, vmulq_f64(kv, am));
                        ar[m - j] = vaddq_f64(am, vmulq_f64(kv, aj));
                    }
                    if ((m & 1) == 0) {
                        float64x2_t const amid = ar[m / 2];
                        ar[m / 2] = vaddq_f64(amid, vmulq_f64(kv, amid));
                    }
                    ar[m] = kv;
                    E = vmulq_f64(E, vsubq_f64(one, vmulq_f64(kv, kv)));
                    pen_scale = vmulq_f64(pen_scale, step_pen_v);
                    float64x2_t const score = vmulq_f64(E, pen_scale);
                    vst1q_f64(E_arr, E);
                    vst1q_f64(sc_arr, score);
                    for (int l = 0; l < 2; ++l) {
                        if ((active_mask & (1 << l)) != 0 && sc_arr[l] < best_score[l]) {
                            best_score[l] = sc_arr[l];
                            best_E[l] = E_arr[l];
                            best_m[l] = m;
                        }
                    }
                }
            }

            for (int l = 0; l < 2; ++l) {
                if (!valid[l]) {
                    out_costs[l] = 8.0;
                    continue;
                }
                double const var = std::max(0.25, best_E[l] / len_arr[l]);
                double const bps = std::max(0.5, 0.5 * takx::det::det_log2(var) + 2.05);
                out_costs[l] = len_arr[l] * bps + kDpBitsPerTap * static_cast<double>(best_m[l]);
            }
        }
#endif
    } // namespace

    // Prefix-autocorrelation O(M^2) Dynamic Programming Variable-Boundary Subframe Splitter.
    // Returns up to 3 distinct candidate segmentations ({n_samples}, coarse 2..3-split, fine split)
    // from a single unpenalized DP table.
    std::vector<std::vector<int>> dp_choose_subframe_candidates(const int64_t *x, int n_samples, int max_sf,
                                                                bool fast_mode) {
        if (max_sf <= 1 || n_samples < 512) return {{n_samples}};

        // Keep 512-sample atom granularity on 49152-sample -p4m frames (matching 32768-sample -p4).
        int const max_m = fast_mode ? 32 : ((n_samples > 32768) ? 96 : 64);
        int atom = (n_samples >= 4096) ? 256 : 128;
        if (n_samples / atom > max_m) {
            atom = (((n_samples + max_m - 1) / max_m) + 127) & ~127;
        }
        int const M = std::min(max_m, n_samples / atom);
        if (M < 2) return {{n_samples}};

        thread_local std::vector<double> tl_xd;
        thread_local std::vector<int> tl_bounds;
        thread_local std::vector<std::array<double, kDpOrdConst + 1>> tl_pref_r;
        thread_local std::vector<std::array<double, kDpOrdConst + 1>> tl_border_r;
        thread_local std::vector<int> tl_pair_a;
        thread_local std::vector<int> tl_pair_b;
        thread_local std::vector<double> tl_cost_mat;
        thread_local std::vector<double> tl_dp;
        thread_local std::vector<int> tl_par;

        if (tl_xd.size() < static_cast<size_t>(n_samples)) tl_xd.resize(static_cast<size_t>(n_samples));
        double *xd = tl_xd.data();
        for (int i = 0; i < n_samples; ++i) xd[i] = static_cast<double>(x[i]);

        int const mp1 = M + 1;
        if (tl_bounds.size() < static_cast<size_t>(mp1)) tl_bounds.resize(static_cast<size_t>(mp1));
        int *bounds = tl_bounds.data();
        for (int a = 0; a < M; ++a) bounds[a] = a * atom;
        bounds[M] = n_samples;

        constexpr int kDpOrd = kDpOrdConst;
        if (tl_pref_r.size() < static_cast<size_t>(mp1)) tl_pref_r.resize(static_cast<size_t>(mp1));
        if (tl_border_r.size() < static_cast<size_t>(M)) tl_border_r.resize(static_cast<size_t>(M));
        tl_pref_r[0].fill(0.0);

#if TAK_X86_SIMD
        bool const use_avx2 = takx::simd::cpu_supports_avx2();
#elif TAK_ARM_NEON
        bool const use_neon = !takx::simd::simd_disabled();
#endif

        // Subtract left-border cross-terms so every interval [s0, s1) uses exact positive-definite
        // Toeplitz autocorrelation (preventing spurious early Levinson-Durbin aborts on steep signals).
        for (int a = 0; a < M; ++a) {
            auto &prev = tl_pref_r[static_cast<size_t>(a)];
            auto &cur = tl_pref_r[static_cast<size_t>(a) + size_t{1}];
            auto &bord = tl_border_r[static_cast<size_t>(a)];
            bord.fill(0.0);
            int const s0 = bounds[a];
            int const s1 = bounds[a + 1];

            bool did_fast_pref = false;
#if TAK_X86_SIMD
            if (use_avx2 && (s1 - s0) >= kDpOrd && (s0 == 0 || s0 >= kDpOrd)) {
                did_fast_pref = true;
            }
#elif TAK_ARM_NEON
            if (use_neon && (s1 - s0) >= kDpOrd && (s0 == 0 || s0 >= kDpOrd)) {
                did_fast_pref = true;
            }
#endif
            if (did_fast_pref) {
                std::array<double, kDpOrd + 1> acc{};
                int const i_mid = s0 + kDpOrd;
                if (s0 == 0) {
                    for (int i = 0; i < i_mid; ++i) {
                        double const x_s = xd[i];
                        for (int lag = 0; lag <= i; ++lag) {
                            acc[static_cast<size_t>(lag)] += x_s * xd[i - lag];
                        }
                    }
                } else {
                    for (int i = s0; i < i_mid; ++i) {
                        double const x_s = xd[i];
                        for (int lag = 0; lag <= kDpOrd; ++lag) {
                            acc[static_cast<size_t>(lag)] += x_s * xd[i - lag];
                        }
                        int const d = i - s0 + 1;
                        bord[static_cast<size_t>(d)] = acc[static_cast<size_t>(d)];
                    }
                }
                if (i_mid < s1) {
#if TAK_X86_SIMD
                    dp_pref_bulk_avx2(xd, i_mid, s1, acc);
#elif TAK_ARM_NEON
                    dp_pref_bulk_neon(xd, i_mid, s1, acc);
#endif
                }
                for (int lag = 0; lag <= kDpOrd; ++lag) {
                    cur[static_cast<size_t>(lag)] = prev[static_cast<size_t>(lag)] + acc[static_cast<size_t>(lag)];
                }
            } else {
                cur = prev;
                for (int lag = 0; lag <= kDpOrd; ++lag) {
                    double acc = 0.0;
                    int const i0 = std::max(s0, lag);
                    for (int i = i0; i < s1; ++i) {
                        acc += xd[i] * xd[i - lag];
                    }
                    cur[static_cast<size_t>(lag)] += acc;
                    if (s0 > 0 && lag > 0) {
                        double bacc = 0.0;
                        int const bi_end = std::min(s1, s0 + lag);
                        for (int i = s0; i < bi_end; ++i) {
                            bacc += xd[i] * xd[i - lag];
                        }
                        bord[static_cast<size_t>(lag)] = bacc;
                    }
                }
            }
        }
        count_lpc_search_macs((static_cast<uint64_t>(kDpOrd) + 1ULL) * static_cast<uint64_t>(n_samples));

        auto interval_cost = [&](int a, int b) -> double {
            int const len = bounds[b] - bounds[a];
            std::array<double, kDpOrd + 1> r{};
            const auto &pb = tl_pref_r[static_cast<size_t>(b)];
            const auto &pa = tl_pref_r[static_cast<size_t>(a)];
            const auto &ba = tl_border_r[static_cast<size_t>(a)];
            for (int lag = 0; lag <= kDpOrd; ++lag) {
                r[static_cast<size_t>(lag)] =
                    pb[static_cast<size_t>(lag)] - pa[static_cast<size_t>(lag)] - ba[static_cast<size_t>(lag)];
            }
            if (r[0] <= 1e-6) return 8.0;
            r[0] *= 1.0001;
            double E = r[0];
            // Charge per-tap quantized PARCOR cost (MDL/AIC) without libm calls inside the loop so
            // short subframes do not over-fit up to kDpOrd free taps when comparing against longer ones.
            double const step_pen = 1.0 + (2.0 * kDpBitsPerTap * kDpLn2) / static_cast<double>(len);
            double pen_scale = 1.0;
            double best_score = E;
            double best_E = E;
            int best_m = 0;
            std::array<double, kDpOrd + 1> ar{};
            for (int m = 1; m <= kDpOrd; ++m) {
                double acc = r[static_cast<size_t>(m)];
                for (int j = 1; j < m; ++j) acc += ar[static_cast<size_t>(j)] * r[static_cast<size_t>(m - j)];
                if (E <= 1e-12) break;
                double const k = -acc / E;
                if (!std::isfinite(k) || std::abs(k) >= 0.99999) break;
                int const half = (m - 1) / 2;
                for (int j = 1; j <= half; ++j) {
                    double const aj = ar[static_cast<size_t>(j)];
                    double const am = ar[static_cast<size_t>(m - j)];
                    ar[static_cast<size_t>(j)] = aj + k * am;
                    ar[static_cast<size_t>(m - j)] = am + k * aj;
                }
                if ((m & 1) == 0) {
                    double const amid = ar[static_cast<size_t>(m / 2)];
                    ar[static_cast<size_t>(m / 2)] = amid + k * amid;
                }
                ar[static_cast<size_t>(m)] = k;
                E *= (1.0 - k * k);
                pen_scale *= step_pen;
                double const score = E * pen_scale;
                if (score < best_score) {
                    best_score = score;
                    best_E = E;
                    best_m = m;
                }
            }
            double const var = std::max(0.25, best_E / static_cast<double>(len));
            double const bps = std::max(0.5, 0.5 * takx::det::det_log2(var) + 2.05);
            return static_cast<double>(len) * bps + kDpBitsPerTap * static_cast<double>(best_m);
        };

        size_t const cm_sz = static_cast<size_t>(M) * static_cast<size_t>(mp1);
        if (tl_cost_mat.size() < cm_sz) tl_cost_mat.resize(cm_sz);
        double *cost_mat = tl_cost_mat.data();

        size_t const n_pairs = static_cast<size_t>(M) * static_cast<size_t>(M + 1) / size_t{2};
        if (tl_pair_a.size() < n_pairs) tl_pair_a.resize(n_pairs);
        if (tl_pair_b.size() < n_pairs) tl_pair_b.resize(n_pairs);
        size_t pidx = 0;
        for (int a = 0; a < M; ++a) {
            for (int b = a + 1; b <= M; ++b) {
                tl_pair_a[pidx] = a;
                tl_pair_b[pidx] = b;
                ++pidx;
            }
        }

        size_t pi = 0;
#if TAK_X86_SIMD
        if (use_avx2) {
            double costs4[4];
            for (; pi + size_t{4} <= n_pairs; pi += size_t{4}) {
                dp_interval_cost_x4_avx2(tl_pref_r.data(), tl_border_r.data(), bounds, tl_pair_a.data() + pi,
                                         tl_pair_b.data() + pi, costs4);
                for (int l = 0; l < 4; ++l) {
                    size_t const a = static_cast<size_t>(tl_pair_a[pi + static_cast<size_t>(l)]);
                    size_t const b = static_cast<size_t>(tl_pair_b[pi + static_cast<size_t>(l)]);
                    cost_mat[a * static_cast<size_t>(mp1) + b] = costs4[l];
                }
            }
        }
#elif TAK_ARM_NEON
        if (use_neon) {
            double costs2[2];
            for (; pi + size_t{2} <= n_pairs; pi += size_t{2}) {
                dp_interval_cost_x2_neon(tl_pref_r.data(), tl_border_r.data(), bounds, tl_pair_a.data() + pi,
                                         tl_pair_b.data() + pi, costs2);
                for (int l = 0; l < 2; ++l) {
                    size_t const a = static_cast<size_t>(tl_pair_a[pi + static_cast<size_t>(l)]);
                    size_t const b = static_cast<size_t>(tl_pair_b[pi + static_cast<size_t>(l)]);
                    cost_mat[a * static_cast<size_t>(mp1) + b] = costs2[l];
                }
            }
        }
#endif
        for (; pi < n_pairs; ++pi) {
            int const a = tl_pair_a[pi];
            int const b = tl_pair_b[pi];
            cost_mat[static_cast<size_t>(a) * static_cast<size_t>(mp1) + static_cast<size_t>(b)] = interval_cost(a, b);
        }

        int const Kmax = std::min(max_sf, M);
        size_t const dp_sz = static_cast<size_t>(Kmax + 1) * static_cast<size_t>(mp1);
        if (tl_dp.size() < dp_sz) tl_dp.resize(dp_sz);
        if (tl_par.size() < dp_sz) tl_par.resize(dp_sz);
        double *dp = tl_dp.data();
        int *par = tl_par.data();
        std::fill_n(dp, dp_sz, 1e30);
        std::fill_n(par, dp_sz, 0);

        for (int b = 1; b <= M; ++b) {
            dp[mp1 + b] = cost_mat[b];
        }
        for (int k = 2; k <= Kmax; ++k) {
            int const b_start = (k == Kmax) ? M : k;
            double *dp_k = dp + static_cast<size_t>(k) * static_cast<size_t>(mp1);
            double const *dp_km1 = dp + static_cast<size_t>(k - 1) * static_cast<size_t>(mp1);
            int *par_k = par + static_cast<size_t>(k) * static_cast<size_t>(mp1);
            for (int b = b_start; b <= M; ++b) {
                double best_v = 1e30;
                int best_a = k - 1;
                for (int a = k - 1; a < b; ++a) {
                    double const cand =
                        dp_km1[a] +
                        cost_mat[static_cast<size_t>(a) * static_cast<size_t>(mp1) + static_cast<size_t>(b)];
                    if (cand < best_v) {
                        best_v = cand;
                        best_a = a;
                    }
                }
                dp_k[b] = best_v;
                par_k[b] = best_a;
            }
        }

        auto extract_k = [&](int target_k) {
            std::vector<int> lens;
            int cur_b = M;
            for (int k = target_k; k >= 1; --k) {
                int const a = (k == 1) ? 0 : par[static_cast<size_t>(k) * static_cast<size_t>(mp1) + cur_b];
                lens.push_back(bounds[cur_b] - bounds[a]);
                cur_b = a;
            }
            std::reverse(lens.begin(), lens.end());
            return lens;
        };

        // Fixed per-split header + rANS overhead (160 bits); per-tap PARCOR cost is charged in interval_cost.
        constexpr double kRealisticPenalty = 160.0;
        int best_k = 1;
        double best_total = dp[mp1 + M];
        for (int k = 2; k <= Kmax; ++k) {
            double const v = dp[static_cast<size_t>(k) * static_cast<size_t>(mp1) + M] +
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

        // Also offer best coarse 2..3 split when either 1-subframe or >=4-subframe won.
        int best_coarse_k = 1;
        double best_coarse_v = dp[mp1 + M];
        for (int k = 2; k <= std::min(3, Kmax); ++k) {
            double const v =
                dp[static_cast<size_t>(k) * static_cast<size_t>(mp1) + M] + static_cast<double>(k - 1) * 200.0;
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

    // SIMD-accelerated order-16 shift-left Burg segmented L1 channel bit estimator.
    double quick_channel_cost(const int64_t *x, int len) {
        if (len < 32) return rans::estimate_residual_bits(x, len);
        if (RX(QCC, 0) == 1 || RX(QCC, 0) == 2) {
            // Fixed differences of order 1 to 3, smallest mean magnitude for each 64 (1) or for all samples (2).
            double bits = 48.0;
            int const seg = RX(QCC, 0) == 1 ? 64 : len;
            for (int s0 = 3; s0 < len; s0 += seg) {
                int const s1 = std::min(len, s0 + seg);
                int64_t s[4]{};
                for (int i = s0; i < s1; ++i) {
                    int64_t const d1 = x[i] - x[i - 1];
                    int64_t const d2 = d1 - x[i - 1] + x[i - 2];
                    int64_t const d3 = d2 - x[i - 1] + 2 * x[i - 2] - x[i - 3];
                    s[0] += std::abs(x[i]); s[1] += std::abs(d1); s[2] += std::abs(d2); s[3] += std::abs(d3);
                }
                double const ma = static_cast<double>(std::min(std::min(s[0], s[1]), std::min(s[2], s[3]))) / static_cast<double>(s1 - s0);
                bits += static_cast<double>(s1 - s0) * ((ma < 0.25) ? (ma * 4.4 + 0.12) : (takx::det::det_log2(ma + 0.32) + 2.40));
            }
            return bits;
        }
        if (RX(QCC, 0) >= 3) {
            // Energy of the windowed autocorrelation at order 8 (3) or 16 (4); 5: 16 without a window.
            int const o = RX(QCC, 0) == 3 ? 8 : 16;
            std::vector<uint8_t> const gs{0u};
            std::vector<std::vector<int32_t>> q;
            std::vector<double> E;
            compute_windowed_parcor_multi(x, len, o, RX(QCC, 0) == 5 ? 0 : 1, gs, q, &E);
            double e = 1e30;
            for (double v : E) e = std::min(e, v);
            if (e >= 1e29) return 8.0;
            return static_cast<double>(len) * std::max(0.1, 0.5 * takx::det::det_log2(std::max(e, 0.02)) + 2.05) + 48.0;
        }
        thread_local std::vector<double> tl_fb;
        size_t const len_u = static_cast<size_t>(len);
        size_t stride = (len_u + size_t{15}) & ~size_t{15};
        if ((stride & size_t{511}) == 0u) stride += size_t{16};
        size_t const need = stride + len_u + size_t{16};
        if (tl_fb.size() < need) tl_fb.resize(need);
        size_t const raw_mod = (reinterpret_cast<uintptr_t>(tl_fb.data()) & uintptr_t{63}) >> 3;
        size_t const align_skip = (size_t{8} - raw_mod) & size_t{7};
        double *f = tl_fb.data() + align_skip;
        double *b = f + stride;
        double E = 0.0;
        double const x0 = static_cast<double>(x[0]);
        E += x0 * x0;
        for (int i = 0; i < len - 1; ++i) {
            double const v1 = static_cast<double>(x[i + 1]);
            double const v0 = static_cast<double>(x[i]);
            f[i] = v1;
            b[i] = v0;
            E += v1 * v1;
        }
        if (E <= 1e-12) return 8.0;
        int const order = std::min(16, len / 4);
        double num = 0.0, den = 0.0;
        takx::simd::burg_dot_d_simd(f, b, nullptr, len - 1, num, den);
        int shifted = 1;
        for (int m = 0; m < order; ++m) {
            int const start = m + 1;
            int const n = len - start;
            if (den <= 1e-18) break;
            double const k = std::clamp(-2.0 * num / den, -0.9999, 0.9999);
            if (m + 1 < order && n - 1 > 2) {
                double fn0 = 0.0, next_num = 0.0, next_den = 0.0;
                (void)takx::simd::burg_update_shift_and_dot_fast_d_simd(f, b, nullptr, n, k, fn0, next_num, next_den);
                ++shifted;
                num = next_num;
                den = next_den;
            } else {
                (void)takx::simd::burg_update_inplace_d_simd<false>(f, b, n, k);
            }
            count_lpc_search_macs(4ULL * static_cast<uint64_t>(n));
        }
        constexpr int kSeg = 64;
        double bits = 48.0;
        int const base_off = order - shifted;
        int const end_off = len - shifted;
        for (int s0 = base_off; s0 < end_off; s0 += kSeg) {
            int const s1 = std::min(end_off, s0 + kSeg);
            double sum_abs = 0.0;
            for (int i = s0; i < s1; ++i) sum_abs += std::abs(f[static_cast<size_t>(i)]);
            double const ma = sum_abs / static_cast<double>(s1 - s0);
            double const bps = (ma < 0.25) ? (ma * 4.4 + 0.12) : (takx::det::det_log2(ma + 0.32) + 2.40);
            bits += static_cast<double>(s1 - s0) * bps;
        }
        return bits;
    }

} // namespace takx::detail
