// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/include/tak_encoder/decorrelate.hpp
#ifndef TAK_ENCODER_DECORRELATE_HPP
#define TAK_ENCODER_DECORRELATE_HPP

#include <cstdint>
#include <vector>

namespace takenc {
    class Decorrelator {
      public:
        Decorrelator() = default;

        struct DecorrelationResult {
            int mode = 0;
            int shift = 0;
            int factor = 0;
            int filter_order = 0;
            bool dval1 = true;
            bool dval2 = true;
            std::vector<int> filter;
            double est_cost = 0.0;
        };

        // Evaluates stereo decorrelation modes (0..7) and returns up to
        // max_candidates best distinct candidates ranked by LPC-aware cost.
        // Does not modify data_c1 or data_c2.
        static std::vector<DecorrelationResult> find_best_candidates(const int32_t *data_c1, const int32_t *data_c2,
                                                                     int len, int max_candidates);

        // Evaluates and applies the single best stereo decorrelation mode in-place.
        static DecorrelationResult apply_decorrelation(int32_t *data_c1, int32_t *data_c2, int len);

        // Applies a chosen DecorrelationResult from (src1, src2) into (dst1, dst2).
        static void apply_result(const DecorrelationResult &res, const int32_t *src1, const int32_t *src2,
                                 int32_t *dst1, int32_t *dst2, int len);

        // Evaluate a single directed multichannel decorrelation step predicting
        // target (chan1) from source (chan2) under MC_DMODES {1, 3, 4, 6}.
        // mode must be 1, 3, 4, or 6. Optional base_c2_hint/base_c1_hint avoid
        // recomputing channel LPC estimates across O(C^2) pairs.
        static bool evaluate_mc_pair(int mode, const int32_t *src_c2, const int32_t *tgt_c1, int len,
                                     DecorrelationResult &res_out, double &gain_bits_out, double base_c2_hint = -1.0,
                                     double base_c1_hint = -1.0);

        // bits per coefficient for a group of four cross-FIR coefficients as coded in the stream (7..14)
        static int filter_code_size(const int *group);

      private:
        static void apply_mode(int mode, int shift, int factor, bool dval1, bool dval2, const std::vector<int> &filter,
                               const int32_t *src1, const int32_t *src2, int32_t *dst1, int32_t *dst2, int len);
    };
} // namespace takenc

#endif // TAK_ENCODER_DECORRELATE_HPP
