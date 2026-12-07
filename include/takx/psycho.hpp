// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_PSYCHO_HPP
#define TAKX_PSYCHO_HPP

#include <array>
#include <cstdint>
#include <vector>

namespace takx {

    struct PsychoStats {
        uint64_t total_samples = 0;  // per-channel sample count processed
        uint64_t total_frames = 0;   // frames processed
        double sum_shift_bits = 0.0; // sum of sample_shift across channel-frames
        uint64_t channel_frames = 0; // total channel-frames processed
        double sum_signal_sq = 0.0;  // sum of original x^2 (full-scale normalized)
        double sum_error_sq = 0.0;   // sum of (q - x)^2 (full-scale normalized)
    };

    /**
     * @brief Human-auditory-system (HAS) psychoacoustic lossy preprocessor and
     *        minimum-phase noise shaper shared by TAK-X and TAK 2.3.3 hybrid modes.
     *
     * Quality levels:
     *   0 = Compact, 1 = Portable, 2 = Standard,
     *   3 = Transparent (default for -lossy), 4 = Extrahigh/Archival,
     *   5 = Audiophile/Near-Lossless (time-domain noise-shaped sample_shift only).
     */
    class PsychoacousticProcessor {
      public:
        PsychoacousticProcessor(int sample_rate, int channels, int bps, int quality);

        void process_frame(std::vector<std::vector<int32_t>> &cur, const std::vector<std::vector<int32_t>> *next,
                           int next_n);

        [[nodiscard]] const PsychoStats &stats() const { return stats_; }

      private:
        static constexpr int kMaxOrder = 10;
        static constexpr int kMaxBark = 26;

        struct QualityParams {
            double mask_margin_db = 1.0;     // dB safety margin below masking threshold
            double max_shape_db = 20.0;      // max noise-shaping dynamic range (dB)
            double lpf_hz = 19200.0;         // smooth ultrasonic roll-off start (Hz)
            double ms_high_hz = 13500.0;     // high-freq masked Side attenuation start (Hz)
            double spectral_strength = 0.50; // 0.0 (off) .. 1.0 (full masked-bin pruning)
            double dither_amp = 1.0;         // TPDF dither amplitude (0.0 .. 1.0)
            double deadzone_scale = 0.0;     // 0.0 (off) .. 1.2 (per-hop predictive dead-zone)
            int shape_order = 10;            // minimum-phase noise-shaping FIR order
            bool enable_spectral = true;     // enable WOLA masked-bin/ultrasonic stage
        };

        struct ChannelState {
            std::vector<double> prev_tail;            // last hop_size samples of previous frame (raw)
            std::vector<double> prev_gain;            // smoothed spectral gains from last hop
            double prev_hop_energy = 0.0;             // for transient onset detection
            double prev_frame_floor = 0.0;            // gentle forward-masking state
            std::array<double, kMaxOrder> err_hist{}; // noise-shaper error feedback history
            bool initialized = false;
        };

        int sample_rate_ = 44100;
        int channels_ = 2;
        int bps_ = 16;
        int quality_ = 3;
        int n_fft_ = 512;
        int hop_ = 256;
        int n_bins_ = 257;
        double full_scale_ = 32768.0;
        double spl_ref_ = 92.0; // 0 dBFS = 92 dB SPL

        QualityParams params_{};
        PsychoStats stats_{};

        std::vector<double> window_;   // exact-COLA sine window sin(pi*(n+0.5)/N)
        std::vector<double> ath_pow_;  // ATH in full-scale squared power units per bin
        std::vector<double> bin_freq_; // frequency in Hz per bin
        std::vector<int> bin_bark_;    // Bark band index per bin
        int num_barks_ = 0;
        std::array<int, kMaxBark> bark_count_{};
        std::array<double, kMaxBark> bark_center_{};
        std::vector<double> spread_mat_; // [num_barks * num_barks] normalized spreading matrix

        std::vector<ChannelState> ch_state_;
        uint64_t rng_state_ = 0x9E3779B97F4A7C15ULL;

        double next_uniform();
        double next_tpdf();

        void compute_masking_threshold(const double *power_bins, double *mask_bins) const;
        int design_noise_shaper(const double *mask_sample_var, int order, double dither_amp, double max_shape_db,
                                std::array<double, kMaxOrder> &a_out) const;
    };

} // namespace takx

#endif // TAKX_PSYCHO_HPP
