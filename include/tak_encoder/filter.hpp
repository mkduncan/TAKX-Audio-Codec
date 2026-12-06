// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/include/tak_encoder/filter.hpp
#ifndef TAK_ENCODER_FILTER_HPP
#define TAK_ENCODER_FILTER_HPP

#include <vector>
#include <cstdint>
#include <array>

namespace takenc {
    constexpr std::array<uint16_t, 16> predictor_sizes = {
        4, 8, 12, 16, 24, 32, 48, 64, 80, 96, 128, 160, 192, 224, 256, 0,
    };

    struct EncoderConfig;

    struct FilterConfig {
        int order_index = 0; // index into predictor_sizes
        int filter_order = 0;
        int filter_quant = 10;
        int dshift = 0;

        int size = 6;
        bool reuse_warmup = false;
        std::vector<int> predictors;
        std::vector<int32_t> warmup_residuals;
        int warmup_lpc_mode = 0;
        std::vector<int32_t> filter_residuals;
        int total_bits = 0;
    };

    // Packing descriptor for filter predictors[4..order-1] matching decoder syntax.
    struct PredictorPacking {
        int esc1 = 0; // 0 -> tmp = size, 1 -> tmp = size - 1
        std::array<int, 64> group_bits{}; // bit width x for each 4-tap group starting at index 4
        int total_bits = 0; // bits for predictors[0..order-1] + group headers
    };

    PredictorPacking compute_predictor_packing(const int *predictors, int filter_order, int size);

    // Search all legal filter orders, dshifts, predictor sizes, warmup modes,
    // and reuse options for a single subframe. subframe_data points to the
    // start of this subframe; when prev_subframe_size > 0, the preceding
    // prev_subframe_size samples before subframe_data are readable for reuse.
    // When deep_estimators == true, also evaluates IRLS L1-weighted Burg,
    // closed-loop size=6 Burg, standard Burg, Tukey, and Hann estimators.
    bool find_best_filter(const int32_t *subframe_data, int subframe_size,
                          int prev_subframe_size, int uval,
                          const EncoderConfig &cfg, FilterConfig &best_out,
                          bool deep_estimators = false);

    // Run quantized PARCOR coordinate-descent refinement on an already selected
    // FilterConfig. Called only on the final winning subframes of a frame so
    // losing partitions and losing stereo/LPC candidates pay zero refinement cost.
    void refine_filter(const int32_t *subframe_data, int subframe_size,
                       int prev_subframe_size, int uval,
                       const EncoderConfig &cfg, FilterConfig &fc);

    // Compute a fast order-24 LPC prediction bit-cost estimate for ranking
    // frame-level lpc_mode and decorrelation candidates.
    double estimate_channel_lpc_bits(const int32_t *samples, int length);

    // Piecewise-stationary (min of whole-frame vs 2-half) LPC bit-cost estimate,
    // preventing mid-frame chord changes or transients from biasing decorrelation ranking.
    double estimate_piecewise_lpc_bits(const int32_t *samples, int length);

    // Compute fast order-16 LPC residuals for filter-aware subframe split planning.
    void compute_guide_residuals(const int32_t *samples, int length, std::vector<int32_t> &out);

    void inverse_lpc(int32_t *data, int mode, int length);

    int estimate_lpc_cost(const int32_t *samples, int length, int lpc_mode);
} // namespace takenc

#endif // TAK_ENCODER_FILTER_HPP
