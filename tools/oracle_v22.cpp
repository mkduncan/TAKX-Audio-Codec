// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/det_math.hpp"
#include "takx/takx_codec.hpp"
#include "takx/takx_rans.hpp"
#include "takx_predictor_internal.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <vector>

namespace {

    struct DiscardStreambuf final : public std::streambuf {
        uint64_t bytes_written = 0;
        int_type overflow(int_type ch) override {
            if (traits_type::eq_int_type(ch, traits_type::eof())) return traits_type::not_eof(ch);
            ++bytes_written;
            return ch;
        }
        std::streamsize xsputn(const char *, std::streamsize n) override {
            if (n > 0) bytes_written += static_cast<uint64_t>(n);
            return n;
        }
    };

    struct PresetSpec {
        std::string name;
        int preset = 2;
        bool max_compression = false;
    };

    PresetSpec parse_preset_name(const std::string &s) {
        if (s == "p2") return {"p2", 2, false};
        if (s == "p3") return {"p3", 3, false};
        if (s == "p4m") return {"p4m", 4, true};
        throw std::runtime_error("Unsupported preset for oracle_v22: " + s + " (expected p2, p3, or p4m)");
    }

    inline int64_t sgn_i64(int64_t v) noexcept {
        return (v > 0) ? 1LL : ((v < 0) ? -1LL : 0LL);
    }

    inline uint64_t abs_u64(int64_t v) noexcept {
        return (v < 0) ? (0ULL - static_cast<uint64_t>(v)) : static_cast<uint64_t>(v);
    }

    inline int16_t scale_reg16(int64_t v, int shift_s) noexcept {
        int64_t const s = (shift_s >= 0) ? (v >> shift_s) : (v << (-shift_s));
        return static_cast<int16_t>(std::clamp<int64_t>(s, -16383LL, 16383LL));
    }

    inline int64_t scale_pred_q15(int64_t dot, int shift_s) noexcept {
        if (shift_s >= 0) {
            return (shift_s <= 15) ? ((dot + (1LL << (14 - shift_s))) >> (15 - shift_s))
                                   : ((dot + 16384LL) >> 15) << (shift_s - 15);
        }
        int64_t const q = (dot + 16384LL) >> 15;
        return (-shift_s < 40) ? (q >> (-shift_s)) : 0LL;
    }

    inline int64_t scale_err_q(int64_t r, int shift_s) noexcept {
        int64_t const s = (shift_s >= 0) ? (r >> shift_s) : (r << std::min(-shift_s, 12));
        return std::clamp<int64_t>(s, -65535LL, 65535LL);
    }

    // Integer Q4 thresholds matching rans::fast_mu_to_center_m boundaries for Backward-Adaptive rANS (9.2).
    const std::array<uint64_t, 255> &get_fast_mode_thresholds_q4() noexcept {
        struct TableHolder {
            std::array<uint64_t, 255> thresh{};
            TableHolder() noexcept {
                for (int m = 0; m < 255; ++m) {
                    uint64_t const mu0 = takx::rans::fast_mode_mu_q4(m);
                    uint64_t const mu1 = takx::rans::fast_mode_mu_q4(m + 1);
                    thresh[static_cast<size_t>(m)] = (mu0 + mu1 + 1ULL) >> 1;
                }
            }
        };
        static const TableHolder kHolder;
        return kHolder.thresh;
    }

    int q4_to_fast_mode(uint64_t mu_q4) noexcept {
        const auto &th = get_fast_mode_thresholds_q4();
        auto it = std::upper_bound(th.begin(), th.end(), mu_q4);
        return static_cast<int>(it - th.begin());
    }

    // Exact Mode-5 ideal code length table: 11.0 - det_log2(freq) + extra_bits for each (sh, li, sym).
    struct FastIdealBitBank {
        std::array<std::array<std::array<double, takx::rans::kFastSyms>, 24>, 8> bits{};
        FastIdealBitBank() noexcept {
            for (size_t sh = 0; sh < 8u; ++sh) {
                for (size_t li = 0; li < 24u; ++li) {
                    for (size_t s = 0; s < static_cast<size_t>(takx::rans::kFastSyms); ++s) {
                        uint16_t const f = takx::rans::kFastGgdFreqs[sh][li][s];
                        double const ex = static_cast<double>(s < 24u ? takx::rans::kFastExtraBitsTable[s] : 0u);
                        bits[sh][li][s] = 11.0 - takx::det::det_log2(static_cast<double>(f)) + ex;
                    }
                }
            }
        }
    };

    const FastIdealBitBank &get_fast_ideal_bank() noexcept {
        static const FastIdealBitBank kBank;
        return kBank;
    }

    struct Exp91Accum {
        int64_t loco_bias_sslms_delta = 0;
        int64_t ema_bias_sslms_delta = 0;
        int64_t ema_bias_only_delta = 0;
        int64_t sslms_only_delta = 0;
        int64_t best_of_all_delta = 0;
        uint64_t channels_checked = 0;
        uint64_t channels_improved = 0;
    };

    struct Exp92Accum {
        int64_t seq_competed_delta = 0;
        int64_t seq_standalone_delta = 0;
        int64_t lane4_competed_delta = 0;
        int64_t lane4_standalone_delta = 0;
        uint64_t channels_checked = 0;
        uint64_t channels_seq_won = 0;
        uint64_t channels_lane4_won = 0;
        double est_decode_work_increase_pct_lower = 5.0;
        double est_decode_work_increase_pct_upper = 9.0;
    };

    struct Exp93Accum {
        int64_t carry_whole_delta = 0;
        int64_t carry_matching_delta = 0;
        int64_t carry_rescaled_delta = 0;
        uint64_t non_keyframes = 0;
        uint64_t whole_continued_ch = 0;
        uint64_t matching_continued_ch = 0;
        uint64_t rescaled_continued_ch = 0;
    };

    struct Exp94Accum {
        int64_t sign_lms_1024_delta = 0;
        int64_t sign_lms_2048_delta = 0;
        int64_t huber_nlms_1024_delta = 0;
        int64_t huber_nlms_2048_delta = 0;
        int64_t sign_lms_1024_repl_delta = 0;
        int64_t huber_nlms_2048_repl_delta = 0;
        uint64_t channels_checked = 0;
        uint64_t accept_sign_1024 = 0;
        uint64_t accept_sign_2048 = 0;
        uint64_t accept_huber_1024 = 0;
        uint64_t accept_huber_2048 = 0;
        double baseline_decode_macs_sum = 0.0;
        double added_decode_macs_sign_1024 = 0.0;
        double added_decode_macs_sign_2048 = 0.0;
        double added_decode_macs_huber_1024 = 0.0;
        double added_decode_macs_huber_2048 = 0.0;
    };

    struct TrackSparseStats {
        std::string track_name;
        int bits_per_sample = 16;
        uint64_t channel_frames = 0;
        uint64_t wb_lt_half_range = 0;
        uint64_t strict_sparse = 0;
        uint64_t raw_lt_half_range = 0;
        int64_t ideal_remap_delta_bytes = 0;
    };

    struct PresetReport {
        PresetSpec spec;
        uint64_t total_pcm_bytes = 0;
        uint64_t total_stream_bytes = 0;
        uint64_t total_frames = 0;
        double avg_decode_macs = 0.0;
        Exp91Accum exp91;
        Exp92Accum exp92;
        Exp93Accum exp93;
        Exp94Accum exp94;
        std::vector<TrackSparseStats> exp95_tracks;
    };

    struct ProbeContext {
        PresetSpec spec;
        int track_bps = 16;
        uint64_t frame_eval_macs_count = 0;
        double frame_decode_macs_sum = 0.0;

        Exp91Accum exp91;
        Exp92Accum exp92;
        Exp93Accum exp93;
        Exp94Accum exp94;
        TrackSparseStats exp95;

        // Per-channel state across K=8 GOP for Experiment 9.3
        std::vector<std::vector<takx::detail::HuberNlmsCarryState>> state_whole;
        std::vector<std::vector<takx::detail::HuberNlmsCarryState>> state_match;
        std::vector<std::vector<takx::detail::HuberNlmsCarryState>> state_rescale;
    };

    // Evaluate Experiment 9.1 on one channel.
    void eval_exp91_channel(const takx::detail::OracleChannelData &oc, const int64_t *par_final, int n, int preset,
                            Exp91Accum &acc) {
        if (oc.all_zero || n < 32) return;
        acc.channels_checked++;

        int const S = static_cast<int>(oc.stage_preds.size());
        int const n_feat = 1 + S;
        // Build stage prediction vectors:
        // u[0][i] = slope of temporal LPC prediction p0[i] - x[i-1], u[1..S][i] = stage_preds[s][i].
        std::vector<std::vector<int64_t>> u(static_cast<size_t>(n_feat),
                                            std::vector<int64_t>(static_cast<size_t>(n), 0));
        for (int i = 1; i < n; ++i) {
            int64_t const p0 = oc.channel_signal[static_cast<size_t>(i)] - oc.lpc_residuals[static_cast<size_t>(i)];
            u[0][static_cast<size_t>(i)] = p0 - oc.channel_signal[static_cast<size_t>(i - 1)];
        }
        for (int s = 0; s < S; ++s) {
            u[static_cast<size_t>(1 + s)] = oc.stage_preds[static_cast<size_t>(s)];
        }

        auto run_variant = [&](bool use_bias, bool loco_bias, bool use_comb, int comb_shift) -> size_t {
            std::array<int64_t, 64> ema_q4{};
            std::array<int32_t, 64> loco_N{};
            loco_N.fill(1);
            std::array<int64_t, 64> loco_B{};
            std::array<int64_t, 64> loco_C{};
            std::array<int64_t, 8> w{};
            std::vector<int64_t> out(static_cast<size_t>(n));
            int64_t prev_r = 0;

            for (int i = 0; i < n; ++i) {
                uint64_t const pa = abs_u64(prev_r);
                int const mb = (pa == 0ULL) ? 0 : std::min(7, static_cast<int>(std::bit_width(pa)) >> 1);
                int const sb = (prev_r > 0) ? 1 : ((prev_r < 0) ? 2 : 0);
                int const sb2 = (u[0][static_cast<size_t>(i)] >= 0) ? 0 : 1;
                size_t const ctx = static_cast<size_t>((mb * 6 + sb * 2 + sb2) & 63);

                int64_t bias = 0;
                if (use_bias) {
                    bias = loco_bias ? loco_C[ctx] : ((ema_q4[ctx] + 8LL) >> 4);
                }

                int64_t comb = 0;
                if (use_comb) {
                    int64_t dot = 0;
                    for (int k = 0; k < n_feat; ++k) {
                        int64_t const uk = std::clamp<int64_t>(u[static_cast<size_t>(k)][static_cast<size_t>(i)],
                                                               -(1LL << 24), 1LL << 24);
                        dot += w[static_cast<size_t>(k)] * uk;
                    }
                    int64_t const half_b = 1LL << (comb_shift - 1);
                    comb = (dot + (dot >= 0 ? half_b : -half_b)) >> comb_shift;
                }

                int64_t const raw_r = oc.final_residuals[static_cast<size_t>(i)];
                int64_t const e = raw_r - (bias + comb);
                out[static_cast<size_t>(i)] = e;
                prev_r = raw_r;

                if (use_bias) {
                    if (loco_bias) {
                        int64_t const err_b = raw_r - comb - loco_C[ctx];
                        loco_B[ctx] += err_b;
                        loco_N[ctx] += 1;
                        if (loco_B[ctx] <= -loco_N[ctx]) {
                            if (loco_C[ctx] > -32768LL) loco_C[ctx]--;
                            loco_B[ctx] += loco_N[ctx];
                            if (loco_B[ctx] <= -loco_N[ctx]) loco_B[ctx] = -loco_N[ctx] + 1;
                        } else if (loco_B[ctx] > 0) {
                            if (loco_C[ctx] < 32767LL) loco_C[ctx]++;
                            loco_B[ctx] -= loco_N[ctx];
                            if (loco_B[ctx] > 0) loco_B[ctx] = 0;
                        }
                        if (loco_N[ctx] >= 64) {
                            loco_N[ctx] >>= 1;
                            loco_B[ctx] >>= 1;
                        }
                    } else {
                        int64_t const target = std::clamp<int64_t>(raw_r - comb, -(1LL << 24), 1LL << 24);
                        ema_q4[ctx] += target - ((ema_q4[ctx] + 8LL) >> 4);
                    }
                }

                if (use_comb) {
                    int64_t const se = sgn_i64(e);
                    if (se != 0) {
                        for (int k = 0; k < n_feat; ++k) {
                            int64_t const su = sgn_i64(u[static_cast<size_t>(k)][static_cast<size_t>(i)]);
                            w[static_cast<size_t>(k)] =
                                std::clamp<int64_t>(w[static_cast<size_t>(k)] + se * su, -1024LL, 1024LL);
                        }
                    }
                }
            }
            return takx::rans::encode_residuals(out.data(), n, preset, par_final).size() + size_t{1};
        };

        size_t const base = oc.baseline_res_bytes;
        size_t const c_loco = run_variant(true, true, true, 12);
        size_t const c_ema10 = run_variant(true, false, true, 10);
        size_t const c_ema12 = run_variant(true, false, true, 12);
        size_t const c_ema14 = run_variant(true, false, true, 14);
        size_t const c_ema = std::min({c_ema10, c_ema12, c_ema14});
        size_t const c_bo = run_variant(true, false, false, 12);
        size_t const c_so = run_variant(false, false, true, 12);
        size_t const c_best = std::min({c_loco, c_ema, c_bo, c_so});

        if (c_loco < base) acc.loco_bias_sslms_delta += static_cast<int64_t>(c_loco) - static_cast<int64_t>(base);
        if (c_ema < base) acc.ema_bias_sslms_delta += static_cast<int64_t>(c_ema) - static_cast<int64_t>(base);
        if (c_bo < base) acc.ema_bias_only_delta += static_cast<int64_t>(c_bo) - static_cast<int64_t>(base);
        if (c_so < base) acc.sslms_only_delta += static_cast<int64_t>(c_so) - static_cast<int64_t>(base);
        if (c_best < base) {
            acc.best_of_all_delta += static_cast<int64_t>(c_best) - static_cast<int64_t>(base);
            acc.channels_improved++;
        }
    }

    // Evaluate Experiment 9.2 (Backward-Adaptive Scale Context rANS) on one channel.
    void eval_exp92_channel(const takx::detail::OracleChannelData &oc, const int64_t *par_final, int n,
                            Exp92Accum &acc) {
        if (oc.all_zero || n < 64) return;
        acc.channels_checked++;

        const auto &ideal_bank = get_fast_ideal_bank();
        std::vector<uint64_t> abs_r(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i) abs_r[static_cast<size_t>(i)] = abs_u64(oc.final_residuals[static_cast<size_t>(i)]);

        int const init_cnt = std::min(n, 32);
        double init_sum = 0.0;
        for (int i = 0; i < init_cnt; ++i) init_sum += static_cast<double>(abs_r[static_cast<size_t>(i)]);
        int const init_m = takx::rans::fast_mu_to_center_m(init_sum / static_cast<double>(init_cnt));
        uint64_t const init_q8 = takx::rans::fast_mode_mu_q4(init_m) << 4;

        uint8_t par_gain = 64u;
        std::vector<uint64_t> par_env_q4;
        if (par_final != nullptr) {
            double sum_c = 0.0, sum_p = 0.0;
            for (int i = 0; i < n; ++i) {
                sum_c += static_cast<double>(abs_r[static_cast<size_t>(i)]);
                sum_p += static_cast<double>(abs_u64(par_final[i]));
            }
            if (sum_p > 1.0 && sum_c > 1.0) {
                par_gain = static_cast<uint8_t>(std::clamp(static_cast<int>((sum_c / sum_p) * 64.0 + 0.5), 1, 255));
            }
            par_env_q4.resize(static_cast<size_t>(n));
            for (int i = 0; i < n; ++i) {
                uint64_t const pe = takx::rans::fast_parent_env_q4_at(par_final, n, i);
                par_env_q4[static_cast<size_t>(i)] = (pe * static_cast<uint64_t>(par_gain) + 32ULL) >> 6;
            }
        }

        auto eval_mode = [&](bool sequential) -> size_t {
            struct Cfg92 {
                int sf;
                int ss;
                int wf;
            };
            static constexpr std::array<Cfg92, 9> kSelfCfgs = {{
                {2, 5, 8},
                {2, 5, 10},
                {3, 6, 8},
                {3, 6, 10},
                {2, 6, 6},
                {2, 6, 10},
                {1, 4, 8},
                {1, 5, 10},
                {3, 7, 8},
            }};
            std::array<int, 4> const wp_list =
                (par_final != nullptr) ? std::array<int, 4>{0, 4, 6, 8} : std::array<int, 4>{0, -1, -1, -1};
            size_t best_bytes = std::numeric_limits<size_t>::max();

            for (const auto &sc : kSelfCfgs) {
                for (int wp : wp_list) {
                    if (wp < 0) continue;
                    std::array<std::array<uint32_t, takx::rans::kFastSyms>, 24> hist{};
                    double fixed_bits = 0.0;

                    if (sequential) {
                        uint64_t fast_q8 = init_q8, slow_q8 = init_q8;
                        for (int i = 0; i < n; ++i) {
                            uint64_t const self_q4 = (static_cast<uint64_t>(sc.wf) * fast_q8 +
                                                      static_cast<uint64_t>(16 - sc.wf) * slow_q8 + 128ULL) >>
                                                     8;
                            uint64_t const est_q4 =
                                (wp > 0) ? ((static_cast<uint64_t>(16 - wp) * self_q4 +
                                             static_cast<uint64_t>(wp) * par_env_q4[static_cast<size_t>(i)] + 8ULL) >>
                                            4)
                                         : self_q4;
                            int const m = q4_to_fast_mode(est_q4);
                            int kb = 0, li = 0;
                            takx::rans::fast_mode_to_kb_lut(m, kb, li);

                            uint64_t const a = abs_r[static_cast<size_t>(i)];
                            uint64_t const q = a >> kb;
                            uint8_t sym = 0, nb = 0;
                            uint64_t ex = 0;
                            takx::rans::encode_ftoken(q, sym, nb, ex);
                            hist[static_cast<size_t>(li)][static_cast<size_t>(sym)]++;
                            fixed_bits += static_cast<double>(kb + (a != 0ULL ? 1 : 0));
                            if (sym == 24u) {
                                int const bw = static_cast<int>(std::bit_width(q));
                                fixed_bits += static_cast<double>(6 + bw);
                            }

                            uint64_t const aq8 = std::min<uint64_t>(a, 1ULL << 32) << 8;
                            int64_t const df = static_cast<int64_t>(aq8) - static_cast<int64_t>(fast_q8);
                            int64_t const ds = static_cast<int64_t>(aq8) - static_cast<int64_t>(slow_q8);
                            fast_q8 = static_cast<uint64_t>(static_cast<int64_t>(fast_q8) + (df >> sc.sf));
                            slow_q8 = static_cast<uint64_t>(static_cast<int64_t>(slow_q8) + (ds >> sc.ss));
                        }
                    } else {
                        std::array<uint64_t, 4> fast_q8{init_q8, init_q8, init_q8, init_q8};
                        std::array<uint64_t, 4> slow_q8{init_q8, init_q8, init_q8, init_q8};
                        for (int i = 0; i < n; ++i) {
                            size_t const l = static_cast<size_t>(i & 3);
                            uint64_t const self_q4 = (static_cast<uint64_t>(sc.wf) * fast_q8[l] +
                                                      static_cast<uint64_t>(16 - sc.wf) * slow_q8[l] + 128ULL) >>
                                                     8;
                            uint64_t const est_q4 =
                                (wp > 0) ? ((static_cast<uint64_t>(16 - wp) * self_q4 +
                                             static_cast<uint64_t>(wp) * par_env_q4[static_cast<size_t>(i)] + 8ULL) >>
                                            4)
                                         : self_q4;
                            int const m = q4_to_fast_mode(est_q4);
                            int kb = 0, li = 0;
                            takx::rans::fast_mode_to_kb_lut(m, kb, li);

                            uint64_t const a = abs_r[static_cast<size_t>(i)];
                            uint64_t const q = a >> kb;
                            uint8_t sym = 0, nb = 0;
                            uint64_t ex = 0;
                            takx::rans::encode_ftoken(q, sym, nb, ex);
                            hist[static_cast<size_t>(li)][static_cast<size_t>(sym)]++;
                            fixed_bits += static_cast<double>(kb + (a != 0ULL ? 1 : 0));
                            if (sym == 24u) {
                                int const bw = static_cast<int>(std::bit_width(q));
                                fixed_bits += static_cast<double>(6 + bw);
                            }

                            uint64_t const aq8 = std::min<uint64_t>(a, 1ULL << 32) << 8;
                            int64_t const df = static_cast<int64_t>(aq8) - static_cast<int64_t>(fast_q8[l]);
                            int64_t const ds = static_cast<int64_t>(aq8) - static_cast<int64_t>(slow_q8[l]);
                            fast_q8[l] = static_cast<uint64_t>(static_cast<int64_t>(fast_q8[l]) + (df >> sc.sf));
                            slow_q8[l] = static_cast<uint64_t>(static_cast<int64_t>(slow_q8[l]) + (ds >> sc.ss));
                        }
                    }

                    double best_sh_bits = std::numeric_limits<double>::infinity();
                    for (size_t sh = 0; sh < 8u; ++sh) {
                        double sym_bits = 0.0;
                        for (size_t li = 0; li < 24u; ++li) {
                            for (size_t s = 0; s < static_cast<size_t>(takx::rans::kFastSyms); ++s) {
                                uint32_t const c = hist[li][s];
                                if (c > 0u) sym_bits += static_cast<double>(c) * ideal_bank.bits[sh][li][s];
                            }
                        }
                        if (sym_bits < best_sh_bits) best_sh_bits = sym_bits;
                    }
                    // Header: 1B mode + 1B cfg + 1B init_m + (wp>0 ? 1B gain : 0) + 3B rans_len + 16B 4 states + 4B
                    // padding = 26/27B
                    size_t const hdr_bytes = (wp > 0) ? 27u : 26u;
                    size_t const total_bytes = hdr_bytes + static_cast<size_t>((fixed_bits + best_sh_bits + 7.0) / 8.0);
                    if (total_bytes < best_bytes) best_bytes = total_bytes;
                }
            }
            return best_bytes;
        };

        size_t const base = oc.baseline_res_bytes;
        size_t const seq_b = eval_mode(true);
        size_t const l4_b = eval_mode(false);
        acc.seq_standalone_delta += static_cast<int64_t>(seq_b) - static_cast<int64_t>(base);
        acc.lane4_standalone_delta += static_cast<int64_t>(l4_b) - static_cast<int64_t>(base);
        if (seq_b < base) {
            acc.seq_competed_delta += static_cast<int64_t>(seq_b) - static_cast<int64_t>(base);
            acc.channels_seq_won++;
        }
        if (l4_b < base) {
            acc.lane4_competed_delta += static_cast<int64_t>(l4_b) - static_cast<int64_t>(base);
            acc.channels_lane4_won++;
        }
    }

    // Evaluate Experiment 9.3 (Carry NLMS State Across Frames, K=8) across GOP.
    void eval_exp93_frame(uint64_t frame_idx, int n, int preset, const takx::detail::OracleFrameData &oracle,
                          ProbeContext &ctx) {
        size_t const n_ch = oracle.channels.size();
        if (ctx.state_whole.size() != n_ch) {
            ctx.state_whole.resize(n_ch);
            ctx.state_match.resize(n_ch);
            ctx.state_rescale.resize(n_ch);
        }
        bool const is_keyframe = (frame_idx % 8ULL == 0ULL);
        if (!is_keyframe) ctx.exp93.non_keyframes++;

        for (int ch : oracle.ch_order) {
            const auto &oc = oracle.channels[static_cast<size_t>(ch)];
            auto &st_w = ctx.state_whole[static_cast<size_t>(ch)];
            auto &st_m = ctx.state_match[static_cast<size_t>(ch)];
            auto &st_r = ctx.state_rescale[static_cast<size_t>(ch)];

            if (oc.all_zero) {
                st_w.clear();
                st_m.clear();
                st_r.clear();
                continue;
            }
            const int64_t *par_lpc = (oc.parent_ch >= 0 && !oracle.channels[static_cast<size_t>(oc.parent_ch)].all_zero)
                                         ? oracle.channels[static_cast<size_t>(oc.parent_ch)].lpc_residuals.data()
                                         : nullptr;
            const int64_t *par_final =
                (oc.parent_ch >= 0 && !oracle.channels[static_cast<size_t>(oc.parent_ch)].all_zero)
                    ? oracle.channels[static_cast<size_t>(oc.parent_ch)].final_residuals.data()
                    : nullptr;

            auto init_chain = [&](std::vector<takx::detail::HuberNlmsCarryState> &chain) {
                chain.resize(oc.huber_stages.size());
                std::vector<int64_t> cur = oc.lpc_residuals;
                std::vector<int64_t> nxt(static_cast<size_t>(n));
                for (size_t s = 0; s < oc.huber_stages.size(); ++s) {
                    const auto &st = oc.huber_stages[s];
                    if (takx::detail::kHuberIsCross[st.tap_code & 7u] && par_lpc == nullptr) {
                        chain[s].valid = false;
                        continue;
                    }
                    takx::detail::run_huber_nlms_carry(cur.data(), nxt.data(), n, st, par_lpc, chain[s], false);
                    cur.swap(nxt);
                }
            };

            if (is_keyframe) {
                init_chain(st_w);
                st_m = st_w;
                st_r = st_w;
                continue;
            }

            size_t const base_total = oc.baseline_res_bytes + oc.huber_stages.size() * size_t{3};

            // Variant A: carry_whole_cascade (re-use previous frame's stage chain with use_carry=true)
            bool whole_accepted = false;
            if (!st_w.empty()) {
                bool can_run = true;
                for (const auto &cst : st_w) {
                    if (!cst.valid || (takx::detail::kHuberIsCross[cst.stage.tap_code & 7u] && par_lpc == nullptr)) {
                        can_run = false;
                        break;
                    }
                }
                if (can_run) {
                    std::vector<takx::detail::HuberNlmsCarryState> trial = st_w;
                    std::vector<int64_t> cur = oc.lpc_residuals;
                    std::vector<int64_t> nxt(static_cast<size_t>(n));
                    for (size_t s = 0; s < trial.size(); ++s) {
                        takx::detail::run_huber_nlms_carry(cur.data(), nxt.data(), n, trial[s].stage, par_lpc, trial[s],
                                                           true);
                        cur.swap(nxt);
                    }
                    size_t const rb = takx::rans::encode_residuals(cur.data(), n, preset, par_final).size();
                    size_t const tot = rb + size_t{1}; // 1-byte continue flag instead of 3*S bytes!
                    if (tot < base_total) {
                        ctx.exp93.carry_whole_delta += static_cast<int64_t>(tot) - static_cast<int64_t>(base_total);
                        ctx.exp93.whole_continued_ch++;
                        st_w = std::move(trial);
                        whole_accepted = true;
                    }
                }
            }
            if (!whole_accepted) {
                init_chain(st_w);
            }

            // Variant B: carry_matching_stages (current frame's stages; carry any matching prev state)
            {
                std::vector<takx::detail::HuberNlmsCarryState> trial(oc.huber_stages.size());
                std::vector<int64_t> cur = oc.lpc_residuals;
                std::vector<int64_t> nxt(static_cast<size_t>(n));
                size_t continued = 0;
                for (size_t s = 0; s < oc.huber_stages.size(); ++s) {
                    const auto &st = oc.huber_stages[s];
                    if (takx::detail::kHuberIsCross[st.tap_code & 7u] && par_lpc == nullptr) {
                        trial[s].valid = false;
                        continue;
                    }
                    bool use_c = false;
                    if (s < st_m.size() && st_m[s].valid) {
                        const auto &ps = st_m[s].stage;
                        use_c = (ps.tap_code == st.tap_code && ps.batch_code == st.batch_code &&
                                 ps.shift_s == st.shift_s && ps.huber_code == st.huber_code && ps.leak == st.leak);
                    }
                    if (use_c) {
                        trial[s] = st_m[s];
                        continued++;
                    }
                    takx::detail::run_huber_nlms_carry(cur.data(), nxt.data(), n, st, par_lpc, trial[s], use_c);
                    cur.swap(nxt);
                }
                if (continued > 0u) {
                    size_t const rb = takx::rans::encode_residuals(cur.data(), n, preset, par_final).size();
                    size_t const tot = rb + oc.huber_stages.size() * size_t{3} + size_t{1};
                    if (tot < base_total) {
                        ctx.exp93.carry_matching_delta += static_cast<int64_t>(tot) - static_cast<int64_t>(base_total);
                        ctx.exp93.matching_continued_ch++;
                    }
                }
                st_m = std::move(trial);
            }

            // Variant C: carry_rescaled (carry when tap_code & batch_code match, rescaling reg_tail on shift delta)
            {
                std::vector<takx::detail::HuberNlmsCarryState> trial(oc.huber_stages.size());
                std::vector<int64_t> cur = oc.lpc_residuals;
                std::vector<int64_t> nxt(static_cast<size_t>(n));
                size_t continued = 0;
                for (size_t s = 0; s < oc.huber_stages.size(); ++s) {
                    const auto &st = oc.huber_stages[s];
                    if (takx::detail::kHuberIsCross[st.tap_code & 7u] && par_lpc == nullptr) {
                        trial[s].valid = false;
                        continue;
                    }
                    bool use_c = false;
                    if (s < st_r.size() && st_r[s].valid) {
                        const auto &ps = st_r[s].stage;
                        use_c = (ps.tap_code == st.tap_code && ps.batch_code == st.batch_code);
                    }
                    if (use_c) {
                        trial[s] = st_r[s];
                        int const dsh = static_cast<int>(st.shift_s) - static_cast<int>(trial[s].stage.shift_s);
                        if (dsh != 0) {
                            uint64_t new_E = 0ULL;
                            for (int16_t &rv : trial[s].reg_tail) {
                                int64_t scaled = (dsh > 0) ? (static_cast<int64_t>(rv) >> std::min(dsh, 15))
                                                           : (static_cast<int64_t>(rv) << std::min(-dsh, 15));
                                rv = static_cast<int16_t>(std::clamp<int64_t>(scaled, -16383LL, 16383LL));
                                new_E += static_cast<uint64_t>(static_cast<int64_t>(rv) * rv);
                            }
                            trial[s].E = new_E;
                            int64_t const ema = (dsh > 0)
                                                    ? (static_cast<int64_t>(trial[s].err_ema) >> std::min(dsh, 15))
                                                    : (static_cast<int64_t>(trial[s].err_ema) << std::min(-dsh, 15));
                            trial[s].err_ema = static_cast<uint64_t>(std::clamp<int64_t>(ema, 16ULL, 1ULL << 30));
                        }
                        continued++;
                    }
                    takx::detail::run_huber_nlms_carry(cur.data(), nxt.data(), n, st, par_lpc, trial[s], use_c);
                    cur.swap(nxt);
                }
                if (continued > 0u) {
                    size_t const rb = takx::rans::encode_residuals(cur.data(), n, preset, par_final).size();
                    size_t const tot = rb + oc.huber_stages.size() * size_t{3} + size_t{1};
                    if (tot < base_total) {
                        ctx.exp93.carry_rescaled_delta += static_cast<int64_t>(tot) - static_cast<int64_t>(base_total);
                        ctx.exp93.rescaled_continued_ch++;
                    }
                }
                st_r = std::move(trial);
            }
        }
    }

    // Long joint-stereo sign-LMS / normalized Huber-NLMS block-8 runner for Experiment 9.4 (T = 1024 or 2048).
    std::vector<int64_t> run_long_joint_filter(const int64_t *sig, int n, const int64_t *par_sig, int T,
                                               bool huber_norm, int param, int8_t shift_s) {
        constexpr int B = 8;
        bool const is_joint = (par_sig != nullptr);
        int const own_taps = is_joint ? (T / 2) : T;
        int const par_taps = is_joint ? (T / 2) : 0;
        int const par_half = par_taps / 2;

        std::vector<int16_t> w_own(static_cast<size_t>(own_taps), 0);
        std::vector<int16_t> w_par(static_cast<size_t>(par_taps), 0);
        std::vector<int16_t> own_reg(static_cast<size_t>(own_taps + n + 16), 0);
        std::vector<int16_t> par_reg;
        if (is_joint) {
            par_reg.assign(static_cast<size_t>(par_taps + n + 16), 0);
            for (int idx = 0; idx < n; ++idx) {
                par_reg[static_cast<size_t>(par_half + idx)] = scale_reg16(par_sig[idx], shift_s);
            }
        }

        uint64_t E = 0ULL;
        if (is_joint) {
            for (int j = 0; j < par_taps; ++j) {
                int64_t const xv = par_reg[static_cast<size_t>(j)];
                E += static_cast<uint64_t>(xv * xv);
            }
        }

        int64_t const mu_q10 = takx::detail::kHuberMu[static_cast<size_t>(param & 7)];
        uint64_t err_ema = 256ULL;
        std::vector<int64_t> out(static_cast<size_t>(n));

        for (int i = 0; i < n; i += B) {
            int const cnt = std::min(B, n - i);
            uint64_t const E_blk = (E >> 6) + 256ULL;
            int const bw = static_cast<int>(std::bit_width(E_blk));
            int64_t const inv_mul =
                mu_q10 *
                static_cast<int64_t>(takx::detail::kRecipQ15[static_cast<size_t>((E_blk >> (bw - 5)) & 15ULL)]);
            int64_t const thresh = std::max<int64_t>(4LL, static_cast<int64_t>((err_ema * 12ULL) >> 6));

            int32_t g_blk[8]{};
            int64_t sgn_blk[8]{};
            bool any_nz = false;
            uint64_t abs_sum = 0ULL;

            for (int k = 0; k < cnt; ++k) {
                const int16_t *ro = own_reg.data() + i + k;
                int64_t dot = 0;
                for (int j = 0; j < own_taps; ++j) {
                    dot += static_cast<int64_t>(w_own[static_cast<size_t>(j)]) * static_cast<int64_t>(ro[j]);
                }
                if (is_joint) {
                    const int16_t *rp = par_reg.data() + i + k;
                    for (int j = 0; j < par_taps; ++j) {
                        dot += static_cast<int64_t>(w_par[static_cast<size_t>(j)]) * static_cast<int64_t>(rp[j]);
                    }
                }
                int64_t const pred = scale_pred_q15(dot, shift_s);
                int64_t const e_val = sig[i + k];
                int64_t const r_val = e_val - pred;
                out[static_cast<size_t>(i + k)] = r_val;

                int64_t const r_s = scale_err_q(r_val, shift_s);
                abs_sum += abs_u64(r_s);

                if (huber_norm) {
                    int64_t const r_clip = std::clamp(r_s, -thresh, thresh);
                    int16_t const gk =
                        (r_clip == 0)
                            ? int16_t{0}
                            : static_cast<int16_t>(std::clamp<int64_t>((r_clip * inv_mul) >> bw, -4096LL, 4096LL));
                    g_blk[k] = static_cast<int32_t>(gk);
                    if (gk != 0) any_nz = true;
                } else {
                    sgn_blk[k] = sgn_i64(r_val);
                    if (sgn_blk[k] != 0) any_nz = true;
                }

                int16_t const xin16 = scale_reg16(e_val, shift_s);
                int64_t const x_out_o = own_reg[static_cast<size_t>(i + k)];
                own_reg[static_cast<size_t>(i + own_taps + k)] = xin16;
                E = E + static_cast<uint64_t>(static_cast<int64_t>(xin16) * xin16) -
                    static_cast<uint64_t>(x_out_o * x_out_o);
                if (is_joint) {
                    int64_t const x_out_p = par_reg[static_cast<size_t>(i + k)];
                    int64_t const x_in_p = par_reg[static_cast<size_t>(i + par_taps + k)];
                    E = E + static_cast<uint64_t>(x_in_p * x_in_p) - static_cast<uint64_t>(x_out_p * x_out_p);
                }
            }

            if (huber_norm && cnt == B) {
                err_ema = ((err_ema * 3ULL) + (abs_sum << 1) + 2ULL) >> 2;
            }

            if (any_nz) {
                int const mu_sh = std::clamp(param, 8, 16);
                int32_t const round_bias = 1 << (mu_sh - 1);
                auto update_vec = [&](std::vector<int16_t> &wv, const int16_t *rb, int taps) {
                    for (int j = 0; j < taps; ++j) {
                        int32_t wj = static_cast<int32_t>(wv[static_cast<size_t>(j)]);
                        wj -= (wj >> 11);
                        int32_t dw = 0;
                        if (huber_norm) {
                            for (int k = 0; k < cnt; ++k) {
                                if (g_blk[k] != 0) {
                                    dw += (static_cast<int32_t>(rb[i + k + j]) * g_blk[k] + 16384) >> 15;
                                }
                            }
                        } else {
                            int32_t acc = 0;
                            for (int k = 0; k < cnt; ++k) {
                                if (sgn_blk[k] != 0) {
                                    acc += static_cast<int32_t>(sgn_blk[k]) * static_cast<int32_t>(rb[i + k + j]);
                                }
                            }
                            dw = (acc + (acc >= 0 ? round_bias : -round_bias)) >> mu_sh;
                        }
                        wv[static_cast<size_t>(j)] = static_cast<int16_t>(std::clamp<int32_t>(wj + dw, -16384, 16384));
                    }
                };
                update_vec(w_own, own_reg.data(), own_taps);
                if (is_joint) update_vec(w_par, par_reg.data(), par_taps);
            }
        }
        return out;
    }

    void eval_exp94_frame(int n, const takx::detail::OracleFrameData &oracle, ProbeContext &ctx) {
        size_t const n_ch = oracle.channels.size();
        ctx.exp94.baseline_decode_macs_sum += oracle.frame_decode_macs;
        for (int ch : oracle.ch_order) {
            const auto &oc = oracle.channels[static_cast<size_t>(ch)];
            if (oc.all_zero || n < 512) continue;
            ctx.exp94.channels_checked++;

            const int64_t *par_lpc = (oc.parent_ch >= 0 && !oracle.channels[static_cast<size_t>(oc.parent_ch)].all_zero)
                                         ? oracle.channels[static_cast<size_t>(oc.parent_ch)].lpc_residuals.data()
                                         : nullptr;
            const int64_t *par_final =
                (oc.parent_ch >= 0 && !oracle.channels[static_cast<size_t>(oc.parent_ch)].all_zero)
                    ? oracle.channels[static_cast<size_t>(oc.parent_ch)].final_residuals.data()
                    : nullptr;

            int8_t const sh_fin = takx::detail::choose_huber_shift_s(oc.final_residuals.data(), n, par_lpc);
            int8_t const sh_lpc = takx::detail::choose_huber_shift_s(oc.lpc_residuals.data(), n, par_lpc);
            double const ch_mac_scale = 1.0 / static_cast<double>(std::max<size_t>(1u, n_ch));

            // Stage-5 sign-LMS 1024 (sweep mu_sh in {11, 13, 15})
            size_t best_s1024 = std::numeric_limits<size_t>::max();
            for (int mu_sh : {11, 13, 15}) {
                auto out = run_long_joint_filter(oc.final_residuals.data(), n, par_lpc, 1024, false, mu_sh, sh_fin);
                best_s1024 =
                    std::min(best_s1024, takx::rans::encode_residuals(out.data(), n, 4, par_final).size() + 4u);
            }
            if (best_s1024 < oc.baseline_res_bytes) {
                ctx.exp94.sign_lms_1024_delta +=
                    static_cast<int64_t>(best_s1024) - static_cast<int64_t>(oc.baseline_res_bytes);
                ctx.exp94.accept_sign_1024++;
                ctx.exp94.added_decode_macs_sign_1024 += (1024.0 * 0.35) * ch_mac_scale;
            }

            // Stage-5 sign-LMS 2048
            size_t best_s2048 = std::numeric_limits<size_t>::max();
            for (int mu_sh : {12, 14}) {
                auto out = run_long_joint_filter(oc.final_residuals.data(), n, par_lpc, 2048, false, mu_sh, sh_fin);
                best_s2048 =
                    std::min(best_s2048, takx::rans::encode_residuals(out.data(), n, 4, par_final).size() + 4u);
            }
            if (best_s2048 < oc.baseline_res_bytes) {
                ctx.exp94.sign_lms_2048_delta +=
                    static_cast<int64_t>(best_s2048) - static_cast<int64_t>(oc.baseline_res_bytes);
                ctx.exp94.accept_sign_2048++;
                ctx.exp94.added_decode_macs_sign_2048 += (2048.0 * 0.35) * ch_mac_scale;
            }

            // Stage-5 Huber-NLMS 1024 & 2048
            size_t best_h1024 = std::numeric_limits<size_t>::max();
            for (int mc : {1, 2}) {
                auto out = run_long_joint_filter(oc.final_residuals.data(), n, par_lpc, 1024, true, mc, sh_fin);
                best_h1024 =
                    std::min(best_h1024, takx::rans::encode_residuals(out.data(), n, 4, par_final).size() + 4u);
            }
            if (best_h1024 < oc.baseline_res_bytes) {
                ctx.exp94.huber_nlms_1024_delta +=
                    static_cast<int64_t>(best_h1024) - static_cast<int64_t>(oc.baseline_res_bytes);
                ctx.exp94.accept_huber_1024++;
                ctx.exp94.added_decode_macs_huber_1024 += (1024.0 * 0.35) * ch_mac_scale;
            }

            size_t best_h2048 = std::numeric_limits<size_t>::max();
            for (int mc : {1, 2}) {
                auto out = run_long_joint_filter(oc.final_residuals.data(), n, par_lpc, 2048, true, mc, sh_fin);
                best_h2048 =
                    std::min(best_h2048, takx::rans::encode_residuals(out.data(), n, 4, par_final).size() + 4u);
            }
            if (best_h2048 < oc.baseline_res_bytes) {
                ctx.exp94.huber_nlms_2048_delta +=
                    static_cast<int64_t>(best_h2048) - static_cast<int64_t>(oc.baseline_res_bytes);
                ctx.exp94.accept_huber_2048++;
                ctx.exp94.added_decode_macs_huber_2048 += (2048.0 * 0.35) * ch_mac_scale;
            }

            // Replacement diagnostic on lpc_residuals
            size_t const base_stage4_tot = oc.baseline_res_bytes + oc.huber_stages.size() * size_t{3};
            {
                auto out = run_long_joint_filter(oc.lpc_residuals.data(), n, par_lpc, 1024, false, 13, sh_lpc);
                size_t const b = takx::rans::encode_residuals(out.data(), n, 4, par_final).size() + size_t{4};
                if (b < base_stage4_tot) {
                    ctx.exp94.sign_lms_1024_repl_delta +=
                        static_cast<int64_t>(b) - static_cast<int64_t>(base_stage4_tot);
                }
            }
            {
                auto out = run_long_joint_filter(oc.lpc_residuals.data(), n, par_lpc, 2048, true, 1, sh_lpc);
                size_t const b = takx::rans::encode_residuals(out.data(), n, 4, par_final).size() + size_t{4};
                if (b < base_stage4_tot) {
                    ctx.exp94.huber_nlms_2048_repl_delta +=
                        static_cast<int64_t>(b) - static_cast<int64_t>(base_stage4_tot);
                }
            }
        }
    }

    // Evaluate Experiment 9.5 (Sparse-Histogram Remap Corpus Scan) on raw PCM & WB-shifted PCM.
    void eval_exp95_frame(int n, const std::vector<std::vector<int64_t>> &raw_planar,
                          const takx::detail::OracleFrameData &oracle, TrackSparseStats &st) {
        std::vector<int64_t> buf(static_cast<size_t>(n));
        for (size_t ch = 0; ch < raw_planar.size(); ++ch) {
            st.channel_frames++;
            // Raw scan
            buf = raw_planar[ch];
            std::sort(buf.begin(), buf.end());
            uint64_t const raw_range = static_cast<uint64_t>(buf.back()) - static_cast<uint64_t>(buf.front()) + 1ULL;
            uint64_t raw_distinct = 1ULL;
            for (int i = 1; i < n; ++i) {
                if (buf[static_cast<size_t>(i)] != buf[static_cast<size_t>(i - 1)]) raw_distinct++;
            }
            if (raw_distinct <= (raw_range - 1ULL) / 2ULL) st.raw_lt_half_range++;

            // Wasted-bit-stripped scan (common_wb + ch extra_wb)
            uint8_t const wb = static_cast<uint8_t>(std::min<int>(31, oracle.common_wb + oracle.channels[ch].extra_wb));
            uint64_t const wb_range = (wb > 0u) ? ((raw_range >> wb) + 1ULL) : raw_range;
            uint64_t const wb_distinct =
                raw_distinct; // Arithmetic right-shift by exact trailing zeros preserves distinct count
            bool const lt_half = (wb_range >= 2ULL) && (wb_distinct * 2ULL < wb_range);
            if (lt_half) st.wb_lt_half_range++;

            uint64_t const strict_cap = std::min<uint64_t>(wb_range, static_cast<uint64_t>(n));
            if (wb_distinct * 2ULL < strict_cap && wb_range > 1ULL) {
                st.strict_sparse++;
            }
        }
    }

    void oracle_frame_callback(void *raw_ctx, uint64_t frame_idx, uint64_t, int n_samples,
                               const std::vector<std::vector<int64_t>> &raw_planar,
                               const takx::detail::OracleFrameData &oracle) {
        auto *ctx = static_cast<ProbeContext *>(raw_ctx);
        ctx->frame_eval_macs_count++;
        ctx->frame_decode_macs_sum += oracle.frame_decode_macs;

        for (int ch : oracle.ch_order) {
            const auto &oc = oracle.channels[static_cast<size_t>(ch)];
            const int64_t *par_final =
                (oc.parent_ch >= 0 && !oracle.channels[static_cast<size_t>(oc.parent_ch)].all_zero)
                    ? oracle.channels[static_cast<size_t>(oc.parent_ch)].final_residuals.data()
                    : nullptr;
            eval_exp91_channel(oc, par_final, n_samples, ctx->spec.preset, ctx->exp91);
            eval_exp92_channel(oc, par_final, n_samples, ctx->exp92);
        }
        eval_exp93_frame(frame_idx, n_samples, ctx->spec.preset, oracle, *ctx);
        if (ctx->spec.name == "p4m") {
            eval_exp94_frame(n_samples, oracle, *ctx);
        }
        if (ctx->spec.name == "p2" || ctx->spec.name == "p4m") {
            eval_exp95_frame(n_samples, raw_planar, oracle, ctx->exp95);
        }
    }

    void run_self_checks() {
        constexpr int kLen = 1024;
        std::vector<int64_t> sig(kLen), par(kLen), out_ref(kLen), out_carry(kLen);
        for (int i = 0; i < kLen; ++i) {
            uint32_t const v1 = static_cast<uint32_t>(i * 1103515245u + 12345u);
            uint32_t const v2 = static_cast<uint32_t>(i * 22695477u + 1u);
            sig[static_cast<size_t>(i)] = static_cast<int32_t>((v1 >> 16) - 16384) * 3LL;
            par[static_cast<size_t>(i)] = static_cast<int32_t>((v2 >> 16) - 16384) * 2LL;
        }
        for (uint8_t tc : {uint8_t{0u}, uint8_t{2u}, uint8_t{4u}, uint8_t{6u}, uint8_t{7u}}) {
            takx::detail::HuberNlmsStage st{tc, 3u, 1u, false, 2, 4u, 4u};
            takx::detail::run_huber_nlms(true, sig.data(), out_ref.data(), kLen, st, par.data());
            takx::detail::HuberNlmsCarryState cs;
            takx::detail::run_huber_nlms_carry(sig.data(), out_carry.data(), kLen, st, par.data(), cs, false);
            if (out_ref != out_carry) {
                throw std::runtime_error("Self-check failed: run_huber_nlms_carry(use_carry=false) != run_huber_nlms");
            }
        }
        for (uint64_t q4 : {0ULL, 1ULL, 15ULL, 64ULL, 512ULL, 4096ULL, 65536ULL, 500000ULL}) {
            int const im = q4_to_fast_mode(q4);
            int const dm = takx::rans::fast_mu_to_center_m(static_cast<double>(q4) / 16.0);
            if (std::abs(im - dm) > 1) {
                throw std::runtime_error("Self-check failed: q4_to_fast_mode diverges from fast_mu_to_center_m");
            }
        }
    }

    double pct_of(int64_t delta, uint64_t base) noexcept {
        return (base == 0ULL) ? 0.0 : (-100.0 * static_cast<double>(delta) / static_cast<double>(base));
    }

    std::string json_escape(const std::string &s) {
        std::string out = "\"";
        for (char c : s) {
            if (c == '\\')
                out += "\\\\";
            else if (c == '"')
                out += "\\\"";
            else
                out += c;
        }
        out += '"';
        return out;
    }

    std::string base_filename(const std::string &p) {
        size_t const pos = p.find_last_of("/\\");
        return (pos == std::string::npos) ? p : p.substr(pos + 1);
    }

    void write_json_report(const std::string &path, const std::vector<PresetReport> &reports) {
        std::ofstream os(path, std::ios::binary | std::ios::trunc);
        if (!os) throw std::runtime_error("Failed to open JSON output: " + path);
        os << std::fixed << std::setprecision(4);
        os << "{\n  \"schema_version\": 1,\n  \"presets\": [\n";
        for (size_t pi = 0; pi < reports.size(); ++pi) {
            const auto &r = reports[pi];
            uint64_t const B = r.total_stream_bytes;
            os << "    {\n";
            os << "      \"preset\": " << json_escape(r.spec.name) << ",\n";
            os << "      \"total_pcm_bytes\": " << r.total_pcm_bytes << ",\n";
            os << "      \"total_stream_bytes\": " << B << ",\n";
            os << "      \"total_frames\": " << r.total_frames << ",\n";
            os << "      \"avg_decode_macs\": " << r.avg_decode_macs << ",\n";
            os << "      \"exp_9_1_bias_combiner\": {\n";
            os << "        \"threshold_pct\": 0.3,\n";
            os << "        \"loco_bias_sslms_bytes\": " << r.exp91.loco_bias_sslms_delta << ",\n";
            os << "        \"loco_bias_sslms_save_pct\": " << pct_of(r.exp91.loco_bias_sslms_delta, B) << ",\n";
            os << "        \"ema_bias_sslms_bytes\": " << r.exp91.ema_bias_sslms_delta << ",\n";
            os << "        \"ema_bias_sslms_save_pct\": " << pct_of(r.exp91.ema_bias_sslms_delta, B) << ",\n";
            os << "        \"ema_bias_only_bytes\": " << r.exp91.ema_bias_only_delta << ",\n";
            os << "        \"ema_bias_only_save_pct\": " << pct_of(r.exp91.ema_bias_only_delta, B) << ",\n";
            os << "        \"sslms_only_bytes\": " << r.exp91.sslms_only_delta << ",\n";
            os << "        \"sslms_only_save_pct\": " << pct_of(r.exp91.sslms_only_delta, B) << ",\n";
            os << "        \"best_of_all_bytes\": " << r.exp91.best_of_all_delta << ",\n";
            os << "        \"best_of_all_save_pct\": " << pct_of(r.exp91.best_of_all_delta, B) << ",\n";
            os << "        \"channels_checked\": " << r.exp91.channels_checked << ",\n";
            os << "        \"channels_improved\": " << r.exp91.channels_improved << "\n";
            os << "      },\n";
            os << "      \"exp_9_2_backward_rans\": {\n";
            os << "        \"threshold_pct\": 0.3,\n";
            os << "        \"seq_competed_bytes\": " << r.exp92.seq_competed_delta << ",\n";
            os << "        \"seq_competed_save_pct\": " << pct_of(r.exp92.seq_competed_delta, B) << ",\n";
            os << "        \"seq_standalone_bytes\": " << r.exp92.seq_standalone_delta << ",\n";
            os << "        \"seq_standalone_save_pct\": " << pct_of(r.exp92.seq_standalone_delta, B) << ",\n";
            os << "        \"lane4_competed_bytes\": " << r.exp92.lane4_competed_delta << ",\n";
            os << "        \"lane4_competed_save_pct\": " << pct_of(r.exp92.lane4_competed_delta, B) << ",\n";
            os << "        \"lane4_standalone_bytes\": " << r.exp92.lane4_standalone_delta << ",\n";
            os << "        \"lane4_standalone_save_pct\": " << pct_of(r.exp92.lane4_standalone_delta, B) << ",\n";
            os << "        \"channels_checked\": " << r.exp92.channels_checked << ",\n";
            os << "        \"channels_seq_won\": " << r.exp92.channels_seq_won << ",\n";
            os << "        \"channels_lane4_won\": " << r.exp92.channels_lane4_won << "\n";
            os << "      },\n";
            os << "      \"exp_9_3_nlms_carry_k8\": {\n";
            os << "        \"threshold_pct\": 0.2,\n";
            os << "        \"carry_whole_bytes\": " << r.exp93.carry_whole_delta << ",\n";
            os << "        \"carry_whole_save_pct\": " << pct_of(r.exp93.carry_whole_delta, B) << ",\n";
            os << "        \"carry_matching_bytes\": " << r.exp93.carry_matching_delta << ",\n";
            os << "        \"carry_matching_save_pct\": " << pct_of(r.exp93.carry_matching_delta, B) << ",\n";
            os << "        \"carry_rescaled_bytes\": " << r.exp93.carry_rescaled_delta << ",\n";
            os << "        \"carry_rescaled_save_pct\": " << pct_of(r.exp93.carry_rescaled_delta, B) << ",\n";
            os << "        \"non_keyframes\": " << r.exp93.non_keyframes << "\n";
            os << "      },\n";
            os << "      \"exp_9_4_long_joint_lms\": {\n";
            os << "        \"threshold_pct\": 0.5,\n";
            double const base_macs = std::max(1.0, r.exp94.baseline_decode_macs_sum);
            os << "        \"sign_lms_1024_bytes\": " << r.exp94.sign_lms_1024_delta << ",\n";
            os << "        \"sign_lms_1024_save_pct\": " << pct_of(r.exp94.sign_lms_1024_delta, B) << ",\n";
            os << "        \"sign_lms_1024_added_macs_pct\": "
               << (100.0 * r.exp94.added_decode_macs_sign_1024 / base_macs) << ",\n";
            os << "        \"sign_lms_2048_bytes\": " << r.exp94.sign_lms_2048_delta << ",\n";
            os << "        \"sign_lms_2048_save_pct\": " << pct_of(r.exp94.sign_lms_2048_delta, B) << ",\n";
            os << "        \"sign_lms_2048_added_macs_pct\": "
               << (100.0 * r.exp94.added_decode_macs_sign_2048 / base_macs) << ",\n";
            os << "        \"huber_nlms_1024_bytes\": " << r.exp94.huber_nlms_1024_delta << ",\n";
            os << "        \"huber_nlms_1024_save_pct\": " << pct_of(r.exp94.huber_nlms_1024_delta, B) << ",\n";
            os << "        \"huber_nlms_1024_added_macs_pct\": "
               << (100.0 * r.exp94.added_decode_macs_huber_1024 / base_macs) << ",\n";
            os << "        \"huber_nlms_2048_bytes\": " << r.exp94.huber_nlms_2048_delta << ",\n";
            os << "        \"huber_nlms_2048_save_pct\": " << pct_of(r.exp94.huber_nlms_2048_delta, B) << ",\n";
            os << "        \"huber_nlms_2048_added_macs_pct\": "
               << (100.0 * r.exp94.added_decode_macs_huber_2048 / base_macs) << ",\n";
            os << "        \"sign_lms_1024_repl_bytes\": " << r.exp94.sign_lms_1024_repl_delta << ",\n";
            os << "        \"huber_nlms_2048_repl_bytes\": " << r.exp94.huber_nlms_2048_repl_delta << ",\n";
            os << "        \"accept_sign_1024\": " << r.exp94.accept_sign_1024 << ",\n";
            os << "        \"accept_huber_2048\": " << r.exp94.accept_huber_2048 << "\n";
            os << "      },\n";
            os << "      \"exp_9_5_sparse_scan\": [\n";
            for (size_t ti = 0; ti < r.exp95_tracks.size(); ++ti) {
                const auto &tr = r.exp95_tracks[ti];
                os << "        {\"track\": " << json_escape(tr.track_name) << ", \"bps\": " << tr.bits_per_sample
                   << ", \"channel_frames\": " << tr.channel_frames
                   << ", \"raw_lt_half_range\": " << tr.raw_lt_half_range
                   << ", \"wb_lt_half_range\": " << tr.wb_lt_half_range << ", \"strict_sparse\": " << tr.strict_sparse
                   << "}" << (ti + 1u < r.exp95_tracks.size() ? "," : "") << "\n";
            }
            os << "      ]\n";
            os << "    }" << (pi + 1u < reports.size() ? "," : "") << "\n";
        }
        os << "  ]\n}\n";
    }

} // namespace

int main(int argc, char **argv) {
    try {
        run_self_checks();

        std::vector<PresetSpec> presets = {
            {"p2", 2, false},
            {"p3", 3, false},
            {"p4m", 4, true},
        };
        int threads = 4;
        std::string json_path;
        std::vector<std::string> wav_paths;

        for (int i = 1; i < argc; ++i) {
            std::string arg = argv[i];
            if (arg == "--presets" && i + 1 < argc) {
                presets.clear();
                std::stringstream ss(argv[++i]);
                std::string tok;
                while (std::getline(ss, tok, ',')) {
                    if (!tok.empty()) presets.push_back(parse_preset_name(tok));
                }
            } else if (arg == "--threads" && i + 1 < argc) {
                threads = std::max(1, std::atoi(argv[++i]));
            } else if (arg == "--json" && i + 1 < argc) {
                json_path = argv[++i];
            } else if (!arg.empty() && arg[0] != '-') {
                wav_paths.push_back(arg);
            } else {
                throw std::runtime_error("Unknown or incomplete argument: " + arg);
            }
        }
        if (wav_paths.empty()) {
            throw std::runtime_error(
                "Usage: takx_oracle_v22 [--presets p2,p3,p4m] [--threads N] [--json out.json] <wav...>");
        }

        std::vector<PresetReport> reports;
        for (const auto &ps : presets) {
            PresetReport pr;
            pr.spec = ps;
            ProbeContext pctx;
            pctx.spec = ps;

            takx::TakxConfig cfg;
            cfg.preset = ps.preset;
            cfg.max_compression = ps.max_compression;
            cfg.threads = threads;
            cfg.write_md5 = true;
            cfg.write_seek_table = true;

            for (const auto &wp : wav_paths) {
                pctx.state_whole.clear();
                pctx.state_match.clear();
                pctx.state_rescale.clear();
                pctx.exp95 = TrackSparseStats{};
                pctx.exp95.track_name = base_filename(wp);

                std::ifstream ifs(wp, std::ios::binary);
                if (!ifs) throw std::runtime_error("Cannot open WAV: " + wp);
                ifs.seekg(0, std::ios::end);
                uint64_t const fsize = static_cast<uint64_t>(ifs.tellg());
                ifs.seekg(0, std::ios::beg);

                DiscardStreambuf dbuf;
                std::ostream null_out(&dbuf);

                takx::detail::set_oracle_observer(oracle_frame_callback, &pctx);
                takx::TakxEncodeResult er;
                try {
                    er = takx::TakxCodec::encode_stream(ifs, null_out, cfg, fsize);
                } catch (...) {
                    takx::detail::set_oracle_observer(nullptr, nullptr);
                    throw;
                }
                takx::detail::set_oracle_observer(nullptr, nullptr);

                pr.total_pcm_bytes += er.input_pcm_bytes;
                pr.total_stream_bytes += er.output_bytes;
                pr.total_frames += er.total_frames;

                if (ps.name == "p2" || ps.name == "p4m") {
                    takx::TakxStreamInfo const info = [&]() {
                        std::ifstream ifs2(wp, std::ios::binary);
                        ifs2.seekg(22, std::ios::beg);
                        uint8_t fmt_b[14]{};
                        ifs2.read(reinterpret_cast<char *>(fmt_b), 14);
                        takx::TakxStreamInfo ti;
                        ti.bits_per_sample = fmt_b[12];
                        return ti;
                    }();
                    pctx.exp95.bits_per_sample = info.bits_per_sample;
                    pr.exp95_tracks.push_back(pctx.exp95);
                }
            }

            pr.avg_decode_macs = (pctx.frame_eval_macs_count > 0ULL)
                                     ? (pctx.frame_decode_macs_sum / static_cast<double>(pctx.frame_eval_macs_count))
                                     : 0.0;
            pr.exp91 = pctx.exp91;
            pr.exp92 = pctx.exp92;
            pr.exp93 = pctx.exp93;
            pr.exp94 = pctx.exp94;
            reports.push_back(pr);

            uint64_t const B = pr.total_stream_bytes;
            std::cout << std::fixed << std::setprecision(3) << "=== Oracle 2.2 Report [" << ps.name << "] base=" << B
                      << " B (" << pr.total_frames << " frames, avg_macs=" << pr.avg_decode_macs << ") ===\n";
            std::cout << "  9.1 Bias+Comb (thr 0.30%): loco+ss=" << pct_of(pr.exp91.loco_bias_sslms_delta, B)
                      << "% ema+ss=" << pct_of(pr.exp91.ema_bias_sslms_delta, B)
                      << "% ema_only=" << pct_of(pr.exp91.ema_bias_only_delta, B)
                      << "% sslms_only=" << pct_of(pr.exp91.sslms_only_delta, B)
                      << "% best=" << pct_of(pr.exp91.best_of_all_delta, B) << "%\n";
            std::cout << "  9.2 Bwd-rANS  (thr 0.30%): seq_comp=" << pct_of(pr.exp92.seq_competed_delta, B)
                      << "% (stand=" << pct_of(pr.exp92.seq_standalone_delta, B)
                      << "%) lane4_comp=" << pct_of(pr.exp92.lane4_competed_delta, B) << "%\n";
            std::cout << "  9.3 NLMS-K8   (thr 0.20%): whole=" << pct_of(pr.exp93.carry_whole_delta, B)
                      << "% match=" << pct_of(pr.exp93.carry_matching_delta, B)
                      << "% rescale=" << pct_of(pr.exp93.carry_rescaled_delta, B) << "%\n";
            if (ps.name == "p4m") {
                double const base_macs = std::max(1.0, pr.exp94.baseline_decode_macs_sum);
                std::cout << "  9.4 Long-LMS  (thr 0.50%): sign1024=" << pct_of(pr.exp94.sign_lms_1024_delta, B)
                          << "% (+" << (100.0 * pr.exp94.added_decode_macs_sign_1024 / base_macs)
                          << "% macs) sign2048=" << pct_of(pr.exp94.sign_lms_2048_delta, B)
                          << "% huber1024=" << pct_of(pr.exp94.huber_nlms_1024_delta, B)
                          << "% huber2048=" << pct_of(pr.exp94.huber_nlms_2048_delta, B) << "% (+"
                          << (100.0 * pr.exp94.added_decode_macs_huber_2048 / base_macs) << "% macs)\n";
            }
            if (ps.name == "p2" || ps.name == "p4m") {
                uint64_t tot_cf = 0, tot_raw = 0, tot_wb = 0, tot_st = 0;
                for (const auto &tr : pr.exp95_tracks) {
                    tot_cf += tr.channel_frames;
                    tot_raw += tr.raw_lt_half_range;
                    tot_wb += tr.wb_lt_half_range;
                    tot_st += tr.strict_sparse;
                }
                std::cout << "  9.5 Sparse scan: ch_frames=" << tot_cf << " raw<R/2=" << tot_raw << " wb<R/2=" << tot_wb
                          << " strict=" << tot_st << "\n";
            }
        }

        if (!json_path.empty()) {
            write_json_report(json_path, reports);
        }
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}
