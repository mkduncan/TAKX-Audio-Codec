// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 mkduncan
// Original TAKX Audio Codec extension (no upstream counterpart in Snesnopic/takdecomp)
#ifndef TAK_ENCODER_PSYCHO_HPP
#define TAK_ENCODER_PSYCHO_HPP

#include <array>
#include <cstdint>
#include <vector>

namespace takenc {

    struct PsychoStats {
        uint64_t total_samples = 0;       // per-channel sample count processed
        uint64_t total_frames = 0;        // frames processed
        double sum_shift_bits = 0.0;      // sum of sample_shift across channel-frames
        uint64_t channel_frames = 0;      // total channel-frames processed
        double sum_signal_sq = 0.0;       // sum of original x^2 (full-scale normalized)
        double sum_error_sq = 0.0;        // sum of (q - x)^2 (full-scale normalized)
    };

    /**
     * @brief Human-auditory-system (HAS) psychoacoustic lossy preprocessor and
     *        minimum-phase noise shaper for TAK 2.3.3.
     *
     * Produces 100% standard TAK 2.3.3 PCM streams playable in any TAK decoder
     * (including reference Takc.exe and FFmpeg) by combining:
     *   1. Short-window (10-12 ms) Bark critical-band simultaneous masking
     *      (Schroeder spreading + SFM/peak tonality) and Terhardt ATH.
     *   2. Zero-latency exact-COLA sine-windowed WOLA perceptual masked-bin
     *      and ultrasonic attenuation with transient pre-echo protection and
     *      high-frequency Mid/Side masked-side cleanup.
     *   3. Minimum-phase Levinson-Durbin spectral-factorization noise shaping
     *      matched to the inverse masking threshold, with hard per-bin NMR
     *      verification, BMLD-safe correlated TPDF dither, anti-windup rail
     *      clamping, and exact power-of-two quantization for TAK's native
     *      per-frame/per-channel sample_shift.
     *
     * Quality levels:
     *   0 = Compact, 1 = Portable, 2 = Standard,
     *   3 = Transparent (default for -lossy), 4 = Extrahigh/Archival,
     *   5 = Audiophile/Near-Lossless (time-domain noise-shaped sample_shift only).
     */
    class PsychoacousticProcessor {
    public:
        PsychoacousticProcessor(int sample_rate, int channels, int bps, int quality);

        /**
         * @brief Process one frame of planar PCM samples in-place.
         *
         * @param cur   Current frame planar PCM [channels][n], modified in-place.
         * @param next  Optional pointer to next frame's planar PCM for exact
         *              seamless WOLA lookahead (nullptr on the final frame).
         * @param next_n Number of samples in `next` (0 if nullptr).
         */
        void process_frame(std::vector<std::vector<int32_t>> &cur,
                           const std::vector<std::vector<int32_t>> *next,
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
            std::vector<double> prev_tail;         // last hop_size samples of previous frame (raw)
            std::vector<double> prev_gain;         // smoothed spectral gains from last hop
            double prev_hop_energy = 0.0;          // for transient onset detection
            double prev_frame_floor = 0.0;         // gentle forward-masking state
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
        double spl_ref_ = 92.0; // 0 dBFS = 92 dB SPL (conservative studio reference)

        QualityParams params_{};
        PsychoStats stats_{};

        std::vector<double> window_;      // exact-COLA sine window sin(pi*(n+0.5)/N)
        std::vector<double> ath_pow_;     // ATH in full-scale squared power units per bin
        std::vector<double> bin_freq_;    // frequency in Hz per bin
        std::vector<int> bin_bark_;       // Bark band index per bin
        int num_barks_ = 0;
        std::array<int, kMaxBark> bark_count_{};
        std::array<double, kMaxBark> bark_center_{};
        std::vector<double> spread_mat_;  // [num_barks * num_barks] normalized spreading matrix

        std::vector<ChannelState> ch_state_;
        uint64_t rng_state_ = 0x9E3779B97F4A7C15ULL;

        // Fast deterministic uniform [0, 1) -> TPDF [-1, 1]
        double next_uniform();
        double next_tpdf();

        // Compute per-bin masking threshold (in full-scale power units) for one spectrum.
        void compute_masking_threshold(const double *power_bins, double *mask_bins) const;

        // Design minimum-phase monic noise-shaping filter A(z) = 1 + sum_{k=1}^order a[k] z^-k
        // matching target noise PSD mask_sample_var[0..n_bins-1], and compute max safe shift b.
        int design_noise_shaper(const double *mask_sample_var, int order,
                                double dither_amp, double max_shape_db,
                                std::array<double, kMaxOrder> &a_out) const;
    };

} // namespace takenc

#endif // TAK_ENCODER_PSYCHO_HPP
