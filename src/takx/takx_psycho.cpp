// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/det_math.hpp"
#include "takx/psycho.hpp"
#include "takx/simd_primitives.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>

namespace takx {
    namespace {
        constexpr double kPi = takx::det::kPi;

        struct Cpx {
            double re = 0.0;
            double im = 0.0;
        };
        inline Cpx operator+(Cpx a, Cpx b) noexcept {
            return {a.re + b.re, a.im + b.im};
        }
        inline Cpx operator-(Cpx a, Cpx b) noexcept {
            return {a.re - b.re, a.im - b.im};
        }
        inline Cpx operator*(Cpx a, Cpx b) noexcept {
            return {a.re * b.re - a.im * b.im, a.re * b.im + a.im * b.re};
        }
        inline Cpx operator*(Cpx a, double s) noexcept {
            return {a.re * s, a.im * s};
        }
        inline Cpx operator*(double s, Cpx a) noexcept {
            return {s * a.re, s * a.im};
        }
        inline Cpx cpx_conj(Cpx a) noexcept {
            return {a.re, -a.im};
        }
        inline double cpx_norm(Cpx a) noexcept {
            return a.re * a.re + a.im * a.im;
        }

        // Fast order-24 Levinson-Durbin LPC bit-cost proxy used to rank psychoacoustic
        // noise-shaping and joint-stereo quantization candidates.
        double estimate_channel_lpc_bits_local(const int32_t *samples, int length) {
            if (length <= 2) return 0.0;
            const int32_t *p = samples + 1;
            int const n = length - 1;
            uint32_t peak = 0u;
            for (int i = 0; i < n; ++i) {
                uint32_t const s = static_cast<uint32_t>(p[i]);
                uint32_t const a = (p[i] < 0) ? (0u - s) : s;
                if (a > peak) peak = a;
            }
            if (peak == 0u) return 7.0;

            int sh = 0;
            while ((peak >> sh) > 32767u) sh++;
            std::vector<double> x(static_cast<size_t>(n));
            for (int i = 0; i < n; ++i) {
                x[static_cast<size_t>(i)] = static_cast<double>(p[i] >> sh);
            }

            int const order = std::min(24, n - 1);
            double r[25]{};
            takx::simd::autocorr_range_d_simd(x.data(), n, r, 0, order);
            if (r[0] <= 0.0 || !std::isfinite(r[0])) return 7.0;

            std::array<double, 25> a{};
            std::array<double, 25> a_prev{};
            double E = r[0];
            double const inv_len = 1.0 / static_cast<double>(std::max(1, n));
            double var = r[0] * inv_len;
            for (int i = 0; i < order; ++i) {
                double sum = r[i + 1];
                for (int j = 0; j < i; ++j) {
                    sum += a_prev[static_cast<size_t>(j)] * r[i - j];
                }
                double k = -sum / E;
                if (!std::isfinite(k)) break;
                if (std::abs(k) >= 0.9995) k = (k > 0.0) ? 0.9995 : -0.9995;
                for (int j = 0; j < i; ++j) {
                    a[static_cast<size_t>(j)] =
                        a_prev[static_cast<size_t>(j)] + k * a_prev[static_cast<size_t>(i - 1 - j)];
                }
                a[static_cast<size_t>(i)] = k;
                E *= (1.0 - k * k);
                if (E <= 1e-12 || !std::isfinite(E)) {
                    var = std::min(var, 1e-12);
                    break;
                }
                var = std::min(var, E * inv_len);
                for (int j = 0; j <= i; ++j) {
                    a_prev[static_cast<size_t>(j)] = a[static_cast<size_t>(j)];
                }
            }
            double const scale_bits = static_cast<double>(sh);
            double const per_sample = std::max(0.5, 0.5 * takx::det::det_log2(std::max(1.0, var)) + scale_bits + 1.5);
            return per_sample * static_cast<double>(n);
        }

        double estimate_piecewise_lpc_bits(const int32_t *samples, int length) {
            double best = estimate_channel_lpc_bits_local(samples, length);
            if (length >= 512) {
                int const half = (length - 1) / 2;
                double const c0 = estimate_channel_lpc_bits_local(samples, half + 1);
                double const c1 = estimate_channel_lpc_bits_local(samples + half, length - half);
                best = std::min(best, c0 + c1 + 90.0);
            }
            return best;
        }

        // In-place iterative radix-2 Cooley-Tukey FFT.
        void fft_radix2(std::vector<Cpx> &buf, bool inverse) {
            size_t const n = buf.size();
            if (n <= 1u) return;

            for (size_t i = 1u, j = 0u; i < n; i++) {
                size_t bit = n >> 1u;
                for (; (j & bit) != 0u; bit >>= 1u) {
                    j ^= bit;
                }
                j ^= bit;
                if (i < j) std::swap(buf[i], buf[j]);
            }

            double const sign = inverse ? 1.0 : -1.0;
            for (size_t len = 2u; len <= n; len <<= 1u) {
                double const ang = sign * 2.0 * kPi / static_cast<double>(len);
                Cpx const wlen{takx::det::det_cos(ang), takx::det::det_sin(ang)};
                size_t const half = len >> 1u;
                for (size_t i = 0u; i < n; i += len) {
                    Cpx w{1.0, 0.0};
                    for (size_t j = 0u; j < half; j++) {
                        Cpx const u = buf[i + j];
                        Cpx const v = buf[i + j + half] * w;
                        buf[i + j] = u + v;
                        buf[i + j + half] = u - v;
                        w = w * wlen;
                    }
                }
            }
            if (inverse) {
                double const inv_n = 1.0 / static_cast<double>(n);
                for (auto &c : buf) c = c * inv_n;
            }
        }

        // Zwicker & Terhardt Bark scale conversion.
        double hz_to_bark(double f_hz) {
            double const f = std::max(0.0, f_hz);
            double const fk = f / 7500.0;
            return 13.0 * takx::det::det_atan(0.00076 * f) + 3.5 * takx::det::det_atan(fk * fk);
        }

        // Terhardt Absolute Threshold of Hearing (dB SPL), capped safely for ultrasonics.
        double ath_db_spl(double f_hz) {
            double const f_clamped = std::clamp(f_hz, 20.0, 24000.0);
            double const fk = f_clamped * 0.001;
            double const ear_dip = fk - 3.3;
            double const fk4 = (fk * fk) * (fk * fk);
            double ath =
                3.64 * takx::det::det_pow(fk, -0.8) - 6.5 * takx::det::det_exp(-0.6 * ear_dip * ear_dip) + 1e-3 * fk4;
            if (f_hz > 20000.0) {
                double const extra = (f_hz - 20000.0) * 0.006;
                ath = std::max(ath, 85.0 + extra);
            }
            return std::clamp(ath, -8.0, 115.0);
        }

        // Schroeder critical-band spreading function (linear power ratio).
        double schroeder_spread(double dz) {
            double const x = dz + 0.474;
            double const db = 15.81 + 7.5 * x - 17.5 * std::sqrt(1.0 + x * x);
            return takx::det::det_pow10(std::clamp(db, -80.0, 0.0) * 0.1);
        }

        double smoothstep01(double t) {
            double const u = std::clamp(t, 0.0, 1.0);
            return u * u * (3.0 - 2.0 * u);
        }

        // Levinson-Durbin solving r[0..order] for monic minimum-phase whitening FIR
        // A(z) = 1 + sum_{k=1}^order a[k-1] * z^-k (strictly stable, |k_m| <= 0.94).
        int levinson_whiten(const double *r, int order, double *a_out) {
            if (r[0] <= 1e-18 || !std::isfinite(r[0]) || order <= 0) return 0;
            double a[16]{};
            double a_prev[16]{};
            double E = r[0];
            int done = 0;
            for (int m = 0; m < order; m++) {
                double sum = r[m + 1];
                for (int j = 0; j < m; j++) {
                    sum += a_prev[j] * r[m - j];
                }
                double k = -sum / E;
                if (!std::isfinite(k)) break;
                k = std::clamp(k, -0.94, 0.94);
                for (int j = 0; j < m; j++) {
                    a[j] = a_prev[j] + k * a_prev[m - 1 - j];
                }
                a[m] = k;
                E *= (1.0 - k * k);
                if (E <= 1e-18 || !std::isfinite(E)) break;
                for (int j = 0; j <= m; j++) a_prev[j] = a[j];
                done = m + 1;
            }
            for (int j = 0; j < done; j++) a_out[j] = a_prev[j];
            for (int j = done; j < order; j++) a_out[j] = 0.0;
            return done;
        }
    } // namespace

    PsychoacousticProcessor::PsychoacousticProcessor(int sample_rate, int channels, int bps, int quality)
        : sample_rate_(std::max(8000, sample_rate)), channels_(std::max(1, channels)), bps_(std::clamp(bps, 8, 24)),
          quality_(std::clamp(quality, 0, 5)) {

        // Choose ~10-12 ms analysis window scaled cleanly by sample rate.
        if (sample_rate_ <= 12000)
            n_fft_ = 128;
        else if (sample_rate_ <= 24000)
            n_fft_ = 256;
        else if (sample_rate_ <= 56000)
            n_fft_ = 512;
        else if (sample_rate_ <= 112000)
            n_fft_ = 1024;
        else
            n_fft_ = 2048;

        hop_ = n_fft_ / 2;
        n_bins_ = n_fft_ / 2 + 1;
        full_scale_ = static_cast<double>(1LL << (bps_ - 1));

        // Quality profile ladder (0 = Compact .. 5 = Audiophile/Near-Lossless).
        // Zero synthetic TPDF dither avoids adding incompressible white entropy to TAK's
        // LPC backend. Transparent modes (q=3..5) keep the entire audible band phase- and
        // amplitude-exact (with strictly ultrasonic-only >20kHz cleanup on high-rate audio),
        // while compact/standard modes (q=0..2) add RD-gated masked-bin & high-freq pruning.
        bool const is_high_sr = (sample_rate_ >= 64000);
        bool const is_8bit = (bps_ <= 8);
        switch (quality_) {
        case 0: // Compact: aggressive HAS masking + RD-gated WOLA + full PPNSQ + Joint M/S
            params_ = {-9.5, 22.0, 14800.0, 2200.0, 0.95, 0.0, 1.15, 8, true};
            break;
        case 1: // Portable: strong HAS masking + RD-gated WOLA + PPNSQ + Joint M/S
            params_ = {-6.0, 20.0, 16400.0, 3200.0, 0.85, 0.0, 1.00, 8, true};
            break;
        case 2: // Standard: balanced perceptual coding + RD-gated WOLA + PPNSQ + Joint M/S
            params_ = {-3.0, 18.0, 18200.0, 4800.0, 0.65, 0.0, 0.85, 8, !is_8bit};
            break;
        case 3: // Transparent (default for -lossy): conservative HAS masking (< 0 dB NMR)
            // Keeps 20Hz-20kHz LPF-free; causal temporal burst dead-zone only on loud intra-frame hits.
            params_ = {+0.5, 16.0, 20000.0, 20000.0, 0.00, 0.0, is_8bit ? 0.0 : 0.45, 8, is_high_sr};
            break;
        case 4: // Extrahigh / Archival: wide masking safety margin, pure RD noise-shaped shift
            params_ = {+3.5, 14.0, 20800.0, 20800.0, 0.00, 0.0, 0.00, 6, is_high_sr};
            break;
        default: // 5 = Audiophile / Near-Lossless: pure time-domain RD noise-shaped sample_shift
            params_ = {+6.5, 12.0, 22050.0, 22050.0, 0.00, 0.0, 0.00, 6, false};
            break;
        }

        // Exact-COLA sine window: w[n]^2 + w[n + N/2]^2 == 1.0 identically.
        window_.resize(static_cast<size_t>(n_fft_));
        for (int i = 0; i < n_fft_; i++) {
            window_[static_cast<size_t>(i)] =
                takx::det::det_sin(kPi * (static_cast<double>(i) + 0.5) / static_cast<double>(n_fft_));
        }

        // Precompute per-bin frequency, Bark band mapping, and critical-band ATH density.
        bin_freq_.resize(static_cast<size_t>(n_bins_));
        ath_pow_.resize(static_cast<size_t>(n_bins_));
        bin_bark_.resize(static_cast<size_t>(n_bins_));
        bark_count_.fill(0);
        bark_center_.fill(0.0);

        int max_b = 0;
        for (int k = 0; k < n_bins_; k++) {
            double const f = static_cast<double>(k) * static_cast<double>(sample_rate_) / static_cast<double>(n_fft_);
            bin_freq_[static_cast<size_t>(k)] = f;
            int b = static_cast<int>(std::floor(hz_to_bark(f)));
            if (f > 20000.0) b = kMaxBark - 1;
            b = std::clamp(b, 0, kMaxBark - 1);
            bin_bark_[static_cast<size_t>(k)] = b;
            bark_count_[static_cast<size_t>(b)]++;
            bark_center_[static_cast<size_t>(b)] += hz_to_bark(f);
            if (b > max_b) max_b = b;
        }
        num_barks_ = max_b + 1;
        for (int b = 0; b < num_barks_; b++) {
            if (bark_count_[static_cast<size_t>(b)] > 0) {
                bark_center_[static_cast<size_t>(b)] /= static_cast<double>(bark_count_[static_cast<size_t>(b)]);
            } else {
                bark_center_[static_cast<size_t>(b)] = static_cast<double>(b) + 0.5;
            }
        }

        // Human hearing integrates broadband noise over each critical (Bark) band, so the
        // per-bin ATH power density divides the band ATH threshold by bark_count[b].
        for (int k = 0; k < n_bins_; k++) {
            double const f = bin_freq_[static_cast<size_t>(k)];
            int const b = bin_bark_[static_cast<size_t>(k)];
            int const cnt = std::max(1, bark_count_[static_cast<size_t>(b)]);
            double const ath_spl = ath_db_spl(f);
            ath_pow_[static_cast<size_t>(k)] =
                takx::det::det_pow10((ath_spl - spl_ref_) * 0.1) / static_cast<double>(cnt);
        }

        // Precompute normalized Bark spreading matrix S[src * num_barks + dst].
        spread_mat_.assign(static_cast<size_t>(num_barks_) * static_cast<size_t>(num_barks_), 0.0);
        for (int src = 0; src < num_barks_; src++) {
            double row_sum = 0.0;
            for (int dst = 0; dst < num_barks_; dst++) {
                double const dz = bark_center_[static_cast<size_t>(dst)] - bark_center_[static_cast<size_t>(src)];
                double const s = schroeder_spread(dz);
                spread_mat_[static_cast<size_t>(src) * static_cast<size_t>(num_barks_) + static_cast<size_t>(dst)] = s;
                row_sum += s;
            }
            if (row_sum > 0.0) {
                double const inv = 1.0 / row_sum;
                for (int dst = 0; dst < num_barks_; dst++) {
                    spread_mat_[static_cast<size_t>(src) * static_cast<size_t>(num_barks_) +
                                static_cast<size_t>(dst)] *= inv;
                }
            }
        }

        ch_state_.resize(static_cast<size_t>(channels_));
        for (auto &st : ch_state_) {
            st.prev_tail.assign(static_cast<size_t>(hop_), 0.0);
            st.prev_gain.assign(static_cast<size_t>(n_bins_), 1.0);
            st.err_hist.fill(0.0);
        }
    }

    double PsychoacousticProcessor::next_uniform() {
        uint64_t x = rng_state_;
        x ^= x >> 12u;
        x ^= x << 25u;
        x ^= x >> 27u;
        rng_state_ = x;
        uint64_t const v = x * 0x2545F4914F6CDD1DULL;
        return static_cast<double>(v >> 11u) * (1.0 / 9007199254740992.0);
    }

    double PsychoacousticProcessor::next_tpdf() {
        return next_uniform() - next_uniform();
    }

    void PsychoacousticProcessor::compute_masking_threshold(const double *power_bins, double *mask_bins) const {
        std::array<double, kMaxBark> band_e{};
        std::array<double, kMaxBark> band_log_sum{};
        std::array<double, kMaxBark> band_peak{};
        band_e.fill(0.0);
        band_log_sum.fill(0.0);
        band_peak.fill(0.0);

        constexpr double kEps = 1e-24;
        for (int k = 0; k < n_bins_; k++) {
            int const b = bin_bark_[static_cast<size_t>(k)];
            double const p = std::max(kEps, power_bins[k]);
            band_e[static_cast<size_t>(b)] += p;
            band_log_sum[static_cast<size_t>(b)] += takx::det::det_log(p);
            if (p > band_peak[static_cast<size_t>(b)]) band_peak[static_cast<size_t>(b)] = p;
        }

        // Spread excitation across Bark bands.
        std::array<double, kMaxBark> spread_e{};
        spread_e.fill(0.0);
        for (int dst = 0; dst < num_barks_; dst++) {
            double acc = 0.0;
            for (int src = 0; src < num_barks_; src++) {
                acc +=
                    band_e[static_cast<size_t>(src)] *
                    spread_mat_[static_cast<size_t>(src) * static_cast<size_t>(num_barks_) + static_cast<size_t>(dst)];
            }
            spread_e[static_cast<size_t>(dst)] = acc;
        }

        // Per-band tonality via combined Spectral Flatness Measure & peak prominence.
        std::array<double, kMaxBark> band_thresh{};
        band_thresh.fill(0.0);
        for (int b = 0; b < num_barks_; b++) {
            int const cnt = bark_count_[static_cast<size_t>(b)];
            if (cnt <= 0) continue;

            double alpha = 0.5;
            if (cnt >= 2) {
                double const am = band_e[static_cast<size_t>(b)] / static_cast<double>(cnt);
                double const gm = takx::det::det_exp(band_log_sum[static_cast<size_t>(b)] / static_cast<double>(cnt));
                double const sfm_db = 10.0 * takx::det::det_log10(std::max(1e-12, gm / std::max(kEps, am)));
                double const alpha_sfm = std::clamp(sfm_db / -45.0, 0.0, 1.0);
                double const crest_db =
                    10.0 * takx::det::det_log10(std::max(1.0, band_peak[static_cast<size_t>(b)] / std::max(kEps, am)));
                double const alpha_crest = std::clamp((crest_db - 2.0) / 10.0, 0.0, 1.0);
                alpha = std::max(alpha_sfm, alpha_crest);
            } else {
                alpha = 0.9;
            }

            // Conservative tone-masking-noise (19..28 dB) vs noise-masking-tone (10.5 dB) + quality margin.
            double const tmn_db = std::clamp(19.0 + 0.45 * bark_center_[static_cast<size_t>(b)], 19.0, 28.0);
            double const nmt_db = 10.5;
            double const offset_db = alpha * tmn_db + (1.0 - alpha) * nmt_db + params_.mask_margin_db;
            double const thr = spread_e[static_cast<size_t>(b)] * takx::det::det_pow10(-offset_db * 0.1);
            band_thresh[static_cast<size_t>(b)] = thr / static_cast<double>(cnt);
        }

        // Combine simultaneous masking with critical-band ATH density.
        double const ath_scale = takx::det::det_pow10(-params_.mask_margin_db * 0.1);
        for (int k = 0; k < n_bins_; k++) {
            int const b = bin_bark_[static_cast<size_t>(k)];
            double const t_ath = ath_pow_[static_cast<size_t>(k)] * ath_scale;
            mask_bins[k] = std::max(t_ath, band_thresh[static_cast<size_t>(b)]);
        }
    }

    int PsychoacousticProcessor::design_noise_shaper(const double *mask_sample_var, int order, double dither_amp,
                                                     double max_shape_db, std::array<double, kMaxOrder> &a_out) const {
        a_out.fill(0.0);
        int const ord = std::clamp(order, 0, kMaxOrder);

        // Clamp target noise PSD dynamic range so the noise-shaping filter stays smooth and stable.
        double m_min = std::numeric_limits<double>::infinity();
        for (int k = 0; k < n_bins_; k++) {
            if (mask_sample_var[k] < m_min) m_min = mask_sample_var[k];
        }
        m_min = std::max(m_min, 1e-8);
        double const m_cap = m_min * takx::det::det_pow10(std::clamp(max_shape_db, 0.0, 24.0) * 0.1);

        // Build full Hermitian inverse spectrum W[k] = 1 / clamped_mask[k], IFFT -> autocorrelation r[0..ord].
        std::vector<Cpx> spec(static_cast<size_t>(n_fft_), Cpx{0.0, 0.0});
        for (int k = 0; k < n_bins_; k++) {
            double const m_clamped = std::clamp(mask_sample_var[k], m_min, m_cap);
            double const w = 1.0 / m_clamped;
            spec[static_cast<size_t>(k)] = Cpx{w, 0.0};
            if (k > 0 && k < n_fft_ - k) {
                spec[static_cast<size_t>(n_fft_ - k)] = Cpx{w, 0.0};
            }
        }
        fft_radix2(spec, true);

        double r[kMaxOrder + 1]{};
        for (int m = 0; m <= ord; m++) {
            r[m] = spec[static_cast<size_t>(m)].re;
        }
        r[0] *= 1.0005;

        int const got = (ord > 0) ? levinson_whiten(r, ord, a_out.data()) : 0;

        // Evaluate exact frequency response |A(e^{j*w_k})|^2 across all bins and find
        // the exact worst-case noise-to-mask ratio R_max = max_k |A(w_k)|^2 / mask[k].
        std::vector<Cpx> a_fft(static_cast<size_t>(n_fft_), Cpx{0.0, 0.0});
        a_fft[0] = Cpx{1.0, 0.0};
        for (int m = 0; m < got; m++) {
            a_fft[static_cast<size_t>(m) + size_t{1}] = Cpx{a_out[static_cast<size_t>(m)], 0.0};
        }
        fft_radix2(a_fft, false);

        double r_max_shaped = 0.0;
        double r_max_flat = 0.0;
        for (int k = 0; k < n_bins_; k++) {
            double const m_true = std::max(1e-8, mask_sample_var[k]);
            double const mag2 = cpx_norm(a_fft[static_cast<size_t>(k)]);
            double const ratio_s = mag2 / m_true;
            double const ratio_f = 1.0 / m_true;
            if (ratio_s > r_max_shaped) r_max_shaped = ratio_s;
            if (ratio_f > r_max_flat) r_max_flat = ratio_f;
        }

        double const q_var_coeff = (1.0 / 12.0) + (dither_amp * dither_amp) * (1.0 / 6.0);

        auto max_shift_for = [&](double r_max) -> int {
            if (r_max <= 0.0 || !std::isfinite(r_max)) return 0;
            double const max_step2 = 1.0 / (q_var_coeff * r_max);
            if (max_step2 < 4.0) return 0;
            int const b = takx::det::floor_log2_pos(max_step2) >> 1;
            return std::clamp(b, 0, std::min(std::max(0, bps_ - 3), 16));
        };

        int const b_shaped = max_shift_for(r_max_shaped);
        int const b_flat = max_shift_for(r_max_flat);

        // Return b_shaped along with the valid minimum-phase shaper filter a_out
        // (even when b_shaped == b_flat, callers can evaluate whether shaping improves
        // perceptual masking at near-zero bitrate cost).
        if (b_flat > b_shaped) {
            a_out.fill(0.0);
            return b_flat;
        }
        return b_shaped;
    }

    void PsychoacousticProcessor::process_frame(std::vector<std::vector<int32_t>> &cur,
                                                const std::vector<std::vector<int32_t>> *next, int next_n) {
        if (cur.empty()) return;
        int const n = static_cast<int>(cur[0].size());
        if (n <= 0) return;

        stats_.total_frames++;
        stats_.total_samples += static_cast<uint64_t>(n);

        int const ch_cnt = std::min(channels_, static_cast<int>(cur.size()));
        if (n < 16) {
            for (int ch = 0; ch < ch_cnt; ch++) {
                for (int i = 0; i < n; i++) {
                    double const v = static_cast<double>(cur[static_cast<size_t>(ch)][static_cast<size_t>(i)]);
                    double const vn = v / full_scale_;
                    stats_.sum_signal_sq += vn * vn;
                }
            }
            stats_.channel_frames += static_cast<uint64_t>(ch_cnt);
            return;
        }

        // Detect digital silence per channel so silent channels stay bit-exact zero (mode 0).
        std::vector<bool> is_silent(static_cast<size_t>(ch_cnt), true);
        for (int ch = 0; ch < ch_cnt; ch++) {
            for (int i = 0; i < n; i++) {
                if (cur[static_cast<size_t>(ch)][static_cast<size_t>(i)] != 0) {
                    is_silent[static_cast<size_t>(ch)] = false;
                    break;
                }
            }
        }

        // Build seamlessly padded extended buffers [left_H | cur_n | right_pad] for exact-COLA WOLA.
        int const num_hops = (n + hop_ - 1) / hop_ + 1;
        int const ext_len = (num_hops + 1) * hop_;

        std::vector<std::vector<double>> ext_in(static_cast<size_t>(ch_cnt),
                                                std::vector<double>(static_cast<size_t>(ext_len), 0.0));
        std::vector<std::vector<double>> ext_out(static_cast<size_t>(ch_cnt),
                                                 std::vector<double>(static_cast<size_t>(ext_len), 0.0));

        for (int ch = 0; ch < ch_cnt; ch++) {
            auto &st = ch_state_[static_cast<size_t>(ch)];
            auto &in_buf = ext_in[static_cast<size_t>(ch)];
            const auto &src = cur[static_cast<size_t>(ch)];

            if (st.initialized) {
                std::copy(st.prev_tail.begin(), st.prev_tail.end(), in_buf.begin());
            } else {
                for (int i = 0; i < hop_; i++) {
                    int const idx = std::min(n - 1, hop_ - 1 - i);
                    in_buf[static_cast<size_t>(i)] = static_cast<double>(src[static_cast<size_t>(idx)]);
                }
            }

            for (int i = 0; i < n; i++) {
                in_buf[static_cast<size_t>(hop_) + static_cast<size_t>(i)] =
                    static_cast<double>(src[static_cast<size_t>(i)]);
            }

            int const right_need = ext_len - (hop_ + n);
            int const avail_next =
                (next != nullptr && ch < static_cast<int>(next->size())) ? std::min(right_need, next_n) : 0;
            for (int i = 0; i < avail_next; i++) {
                in_buf[static_cast<size_t>(hop_) + static_cast<size_t>(n) + static_cast<size_t>(i)] =
                    static_cast<double>((*next)[static_cast<size_t>(ch)][static_cast<size_t>(i)]);
            }
            for (int i = avail_next; i < right_need; i++) {
                int const back = i - avail_next;
                int const src_idx = std::max(0, (hop_ + n + avail_next - 1) - back);
                in_buf[static_cast<size_t>(hop_) + static_cast<size_t>(n) + static_cast<size_t>(i)] =
                    in_buf[static_cast<size_t>(src_idx)];
            }

            if (n >= hop_) {
                for (int i = 0; i < hop_; i++) {
                    st.prev_tail[static_cast<size_t>(i)] = static_cast<double>(
                        src[static_cast<size_t>(n) - static_cast<size_t>(hop_) + static_cast<size_t>(i)]);
                }
            } else {
                int const keep = hop_ - n;
                for (int i = 0; i < keep; i++)
                    st.prev_tail[static_cast<size_t>(i)] =
                        st.prev_tail[static_cast<size_t>(i) + static_cast<size_t>(n)];
                for (int i = 0; i < n; i++)
                    st.prev_tail[static_cast<size_t>(keep) + static_cast<size_t>(i)] =
                        static_cast<double>(src[static_cast<size_t>(i)]);
            }
            st.initialized = true;
        }

        // Compute stereo correlation upfront for BMLD protection on both per-hop and frame masks.
        double stereo_corr = 0.0;
        if (ch_cnt == 2 && !is_silent[0] && !is_silent[1]) {
            double e0 = 0.0, e1 = 0.0, dot = 0.0;
            for (int i = 0; i < n; i++) {
                double const a = static_cast<double>(cur[0][static_cast<size_t>(i)]);
                double const b = static_cast<double>(cur[1][static_cast<size_t>(i)]);
                e0 += a * a;
                e1 += b * b;
                dot += a * b;
            }
            if (e0 > 1.0 && e1 > 1.0) {
                stereo_corr = std::clamp(dot / std::sqrt(e0 * e1), -1.0, 1.0);
            }
        }

        // Per-channel minimum masking threshold across all hops (controls pre-echo) and
        // per-hop minimum masking floor for 5.8 ms intra-frame PPNSQ dead-zone adaptation.
        std::vector<std::vector<double>> min_mask(
            static_cast<size_t>(ch_cnt),
            std::vector<double>(static_cast<size_t>(n_bins_), std::numeric_limits<double>::infinity()));
        std::vector<std::vector<double>> hop_min_m(
            static_cast<size_t>(ch_cnt),
            std::vector<double>(static_cast<size_t>(num_hops), std::numeric_limits<double>::infinity()));

        double sum_w2 = 0.0;
        for (double w : window_) sum_w2 += w * w;
        double const pow_norm = 2.0 / (static_cast<double>(n_fft_) * sum_w2 * full_scale_ * full_scale_);

        // Smooth ultrasonic low-pass curve per bin (cosine taper over 1.8 kHz).
        std::vector<double> lpf_gain(static_cast<size_t>(n_bins_), 1.0);
        if (params_.enable_spectral) {
            double const f_start = params_.lpf_hz;
            double const f_stop = f_start + 1800.0;
            for (int k = 0; k < n_bins_; k++) {
                double const f = bin_freq_[static_cast<size_t>(k)];
                if (f >= f_stop) {
                    lpf_gain[static_cast<size_t>(k)] = 0.0;
                } else if (f > f_start) {
                    double const t = (f - f_start) / (f_stop - f_start);
                    lpf_gain[static_cast<size_t>(k)] = 0.5 * (1.0 + takx::det::det_cos(kPi * t));
                }
            }
        }

        std::vector<std::vector<Cpx>> hop_fft(static_cast<size_t>(ch_cnt),
                                              std::vector<Cpx>(static_cast<size_t>(n_fft_)));
        std::vector<std::vector<double>> hop_pow(static_cast<size_t>(ch_cnt),
                                                 std::vector<double>(static_cast<size_t>(n_bins_)));
        std::vector<std::vector<double>> hop_mask(static_cast<size_t>(ch_cnt),
                                                  std::vector<double>(static_cast<size_t>(n_bins_)));
        std::vector<double> gain_raw(static_cast<size_t>(n_bins_), 1.0);
        std::vector<double> gain_sm(static_cast<size_t>(n_bins_), 1.0);

        for (int h = 0; h < num_hops; h++) {
            int const pos = h * hop_;
            std::vector<bool> is_transient(static_cast<size_t>(ch_cnt), false);

            for (int ch = 0; ch < ch_cnt; ch++) {
                if (is_silent[static_cast<size_t>(ch)]) continue;

                auto &fft_buf = hop_fft[static_cast<size_t>(ch)];
                const auto &in_buf = ext_in[static_cast<size_t>(ch)];
                double hop_e = 0.0;
                for (int i = 0; i < n_fft_; i++) {
                    double const s =
                        in_buf[static_cast<size_t>(pos) + static_cast<size_t>(i)] * window_[static_cast<size_t>(i)];
                    fft_buf[static_cast<size_t>(i)] = Cpx{s, 0.0};
                    hop_e += s * s;
                }
                fft_radix2(fft_buf, false);

                auto &p_bins = hop_pow[static_cast<size_t>(ch)];
                for (int k = 0; k < n_bins_; k++) {
                    double const sc = (k == 0 || k == n_bins_ - 1) ? 0.5 : 1.0;
                    p_bins[static_cast<size_t>(k)] = cpx_norm(fft_buf[static_cast<size_t>(k)]) * pow_norm * sc;
                }

                auto &st = ch_state_[static_cast<size_t>(ch)];
                if (hop_e > 4.0 * std::max(st.prev_hop_energy, 1e-6 * full_scale_ * full_scale_)) {
                    is_transient[static_cast<size_t>(ch)] = true;
                }
                st.prev_hop_energy = hop_e;

                compute_masking_threshold(p_bins.data(), hop_mask[static_cast<size_t>(ch)].data());

                auto &mm = min_mask[static_cast<size_t>(ch)];
                double h_min = std::numeric_limits<double>::infinity();
                for (int k = 0; k < n_bins_; k++) {
                    double m_k = hop_mask[static_cast<size_t>(ch)][static_cast<size_t>(k)];
                    if (m_k < mm[static_cast<size_t>(k)]) {
                        mm[static_cast<size_t>(k)] = m_k;
                    }
                    double m_eff = m_k;
                    if (ch_cnt == 2 && stereo_corr > 0.35 && bin_freq_[static_cast<size_t>(k)] < 1800.0) {
                        double const f_fac = 1.0 - smoothstep01((bin_freq_[static_cast<size_t>(k)] - 600.0) / 1200.0);
                        double const bmld_db = 6.0 * (stereo_corr - 0.35) / 0.65 * f_fac;
                        m_eff *= takx::det::det_pow10(-bmld_db * 0.1);
                    }
                    if (m_eff < h_min) h_min = m_eff;
                }
                hop_min_m[static_cast<size_t>(ch)][static_cast<size_t>(h)] = std::isfinite(h_min) ? h_min : 0.0;
            }

            if (!params_.enable_spectral) continue;

            // Stage C: Error-bounded perceptual masked-bin & ultrasonic pruning.
            // Every attenuated audible bin strictly satisfies (1 - g)^2 * P[k] <= spec_budget * M[k],
            // and audible peaks (> 4x budget) stay at g == 1.000 via peak-preserving dilation smoothing.
            for (int ch = 0; ch < ch_cnt; ch++) {
                if (is_silent[static_cast<size_t>(ch)]) continue;

                auto &fft_buf = hop_fft[static_cast<size_t>(ch)];
                const auto &p_bins = hop_pow[static_cast<size_t>(ch)];
                const auto &m_bins = hop_mask[static_cast<size_t>(ch)];
                auto &st = ch_state_[static_cast<size_t>(ch)];

                double const spec_budget = 0.45 * params_.spectral_strength;
                bool const trans = is_transient[static_cast<size_t>(ch)];

                for (int k = 0; k < n_bins_; k++) {
                    double g = lpf_gain[static_cast<size_t>(k)];
                    if (g > 0.0 && !trans && k >= 2) {
                        double const e_allow = m_bins[static_cast<size_t>(k)] * spec_budget;
                        double const p = p_bins[static_cast<size_t>(k)];
                        if (p <= e_allow) {
                            // Completely masked bin: safe to attenuate strongly toward 0.
                            double const g_mask = 1.0 - params_.spectral_strength;
                            g *= g_mask;
                        } else if (p < 4.0 * e_allow) {
                            // Transition zone: smoothstep bounded below by exact error ceiling 1 - sqrt(e_allow/p).
                            double const r = p / std::max(1e-24, e_allow);
                            double const g_err_floor = std::max(0.0, 1.0 - 1.0 / std::sqrt(r));
                            double const g_smooth = (1.0 - params_.spectral_strength) +
                                                    params_.spectral_strength * smoothstep01((r - 1.0) / 3.0);
                            g *= std::max(g_err_floor, g_smooth);
                        }
                    }
                    gain_raw[static_cast<size_t>(k)] = g;
                }

                // Peak-preserving frequency & temporal smoothing: never drags an audible harmonic down.
                for (int k = 0; k < n_bins_; k++) {
                    double const gl = gain_raw[static_cast<size_t>(std::max(0, k - 1))];
                    double const gc = gain_raw[static_cast<size_t>(k)];
                    double const gr = gain_raw[static_cast<size_t>(std::min(n_bins_ - 1, k + 1))];
                    double const gf = std::max(gc, 0.25 * gl + 0.50 * gc + 0.25 * gr);
                    double const prev = st.prev_gain[static_cast<size_t>(k)];
                    double const gt = (gf >= prev) ? gf : (0.70 * gf + 0.30 * prev);
                    gain_sm[static_cast<size_t>(k)] = gt;
                    st.prev_gain[static_cast<size_t>(k)] = gt;
                }

                fft_buf[0] = fft_buf[0] * gain_sm[0];
                fft_buf[static_cast<size_t>(n_bins_ - 1)] =
                    fft_buf[static_cast<size_t>(n_bins_ - 1)] * gain_sm[static_cast<size_t>(n_bins_ - 1)];
                for (int k = 1; k < n_bins_ - 1; k++) {
                    double const g = gain_sm[static_cast<size_t>(k)];
                    fft_buf[static_cast<size_t>(k)] = fft_buf[static_cast<size_t>(k)] * g;
                    fft_buf[static_cast<size_t>(n_fft_ - k)] = fft_buf[static_cast<size_t>(n_fft_ - k)] * g;
                }
            }

            // High-frequency joint stereo masked-Side cleanup (strictly error-bounded).
            if (ch_cnt == 2 && !is_silent[0] && !is_silent[1] && !is_transient[0] && !is_transient[1]) {
                auto &f0 = hop_fft[0];
                auto &f1 = hop_fft[1];
                for (int k = 1; k < n_bins_ - 1; k++) {
                    double const freq = bin_freq_[static_cast<size_t>(k)];
                    if (freq <= params_.ms_high_hz) continue;
                    double const ramp = smoothstep01((freq - params_.ms_high_hz) / 2500.0);
                    Cpx const m_c = 0.5 * (f0[static_cast<size_t>(k)] + f1[static_cast<size_t>(k)]);
                    Cpx const s_c = 0.5 * (f0[static_cast<size_t>(k)] - f1[static_cast<size_t>(k)]);
                    double const p_s = cpx_norm(s_c) * pow_norm;
                    double const e_allow =
                        std::min(hop_mask[0][static_cast<size_t>(k)], hop_mask[1][static_cast<size_t>(k)]) *
                        (0.45 * params_.spectral_strength);
                    if (p_s < 4.0 * e_allow) {
                        double const r = p_s / std::max(1e-24, e_allow);
                        double const g_floor = (r <= 1.0) ? 0.0 : std::max(0.0, 1.0 - 1.0 / std::sqrt(r));
                        double const g_sm =
                            1.0 - ramp * params_.spectral_strength * (1.0 - smoothstep01((r - 1.0) / 3.0));
                        double const g_s = std::max(g_floor, g_sm);
                        Cpx const s_new = s_c * g_s;
                        f0[static_cast<size_t>(k)] = m_c + s_new;
                        f1[static_cast<size_t>(k)] = m_c - s_new;
                        f0[static_cast<size_t>(n_fft_ - k)] = cpx_conj(f0[static_cast<size_t>(k)]);
                        f1[static_cast<size_t>(n_fft_ - k)] = cpx_conj(f1[static_cast<size_t>(k)]);
                    }
                }
            }

            for (int ch = 0; ch < ch_cnt; ch++) {
                if (is_silent[static_cast<size_t>(ch)]) continue;
                auto &fft_buf = hop_fft[static_cast<size_t>(ch)];
                fft_radix2(fft_buf, true);
                auto &out_buf = ext_out[static_cast<size_t>(ch)];
                for (int i = 0; i < n_fft_; i++) {
                    out_buf[static_cast<size_t>(pos) + static_cast<size_t>(i)] +=
                        fft_buf[static_cast<size_t>(i)].re * window_[static_cast<size_t>(i)];
                }
            }
        }

        // Stage D: Rate-Distortion Competition between Flat, Minimum-Phase Noise-Shaped,
        // and Per-Hop Closed-Loop Predictive Dead-Zone (PPNSQ) Quantization.
        // Both candidates are mathematically guaranteed <= mask_var[k] at every frequency bin;
        // evaluating actual TAK post-LPC bit cost picks whichever truly compresses smaller
        // (preventing noise shapers from spending bits on ultrasonic noise on band-limited audio).
        double const noise_budget = params_.enable_spectral ? (1.0 - 0.35 * params_.spectral_strength) : 1.0;
        double const var_scale = (static_cast<double>(n_fft_) * 0.5) * full_scale_ * full_scale_ * noise_budget;

        std::vector<int> shifts(static_cast<size_t>(ch_cnt), 0);
        std::vector<int> shifts_flat(static_cast<size_t>(ch_cnt), 0);
        std::vector<std::array<double, kMaxOrder>> shapers(static_cast<size_t>(ch_cnt));
        std::vector<double> mask_var(static_cast<size_t>(n_bins_), 0.0);

        for (int ch = 0; ch < ch_cnt; ch++) {
            shapers[static_cast<size_t>(ch)].fill(0.0);
            if (is_silent[static_cast<size_t>(ch)]) continue;

            double r_max_flat = 0.0;
            for (int k = 0; k < n_bins_; k++) {
                double m = min_mask[static_cast<size_t>(ch)][static_cast<size_t>(k)];
                if (!std::isfinite(m)) m = ath_pow_[static_cast<size_t>(k)];

                // BMLD protection below 1.5 kHz when stereo channels are correlated.
                if (ch_cnt == 2 && stereo_corr > 0.35 && bin_freq_[static_cast<size_t>(k)] < 1800.0) {
                    double const f_fac = 1.0 - smoothstep01((bin_freq_[static_cast<size_t>(k)] - 600.0) / 1200.0);
                    double const bmld_db = 6.0 * (stereo_corr - 0.35) / 0.65 * f_fac;
                    m *= takx::det::det_pow10(-bmld_db * 0.1);
                }

                double const mv = std::max(1e-8, m * var_scale);
                mask_var[static_cast<size_t>(k)] = mv;
                if (1.0 / mv > r_max_flat) r_max_flat = 1.0 / mv;
            }

            // Compute flat shift (zero feedback) and shaped shift + filter.
            double const q_var_coeff = (1.0 / 12.0) + (params_.dither_amp * params_.dither_amp) * (1.0 / 6.0);
            double const flat_step2 = (r_max_flat > 0.0) ? (1.0 / (q_var_coeff * r_max_flat)) : 0.0;
            int const b_f =
                (flat_step2 >= 4.0 && std::isfinite(flat_step2))
                    ? std::clamp(takx::det::floor_log2_pos(flat_step2) >> 1, 0, std::min(std::max(0, bps_ - 3), 16))
                    : 0;
            shifts_flat[static_cast<size_t>(ch)] = b_f;
            shifts[static_cast<size_t>(ch)] =
                design_noise_shaper(mask_var.data(), params_.shape_order, params_.dither_amp, params_.max_shape_db,
                                    shapers[static_cast<size_t>(ch)]);
        }

        // Helper: run error-feedback quantization for one channel given (b, a, eh_init).
        int64_t const pcm_min = -(1LL << (bps_ - 1));
        int64_t const pcm_max_full = (1LL << (bps_ - 1)) - 1;

        auto quantize_channel = [&](const double *clean_src, int b, const std::array<double, kMaxOrder> &a,
                                    std::array<double, kMaxOrder> &eh, std::vector<int32_t> &q_out,
                                    std::vector<int32_t> &q_shifted_out) {
            q_out.resize(static_cast<size_t>(n));
            q_shifted_out.resize(static_cast<size_t>(n));
            int active_ord = 0;
            for (int m = 0; m < params_.shape_order; m++) {
                if (std::abs(a[static_cast<size_t>(m)]) > 1e-12) active_ord = m + 1;
            }

            int64_t const step_i = 1LL << b;
            double const step_d = static_cast<double>(step_i);
            double const inv_step = 1.0 / step_d;
            int64_t const q_min = pcm_min;
            int64_t const q_max = (b > 0) ? ((1LL << (bps_ - 1)) - step_i) : pcm_max_full;
            double const e_lim = 1.5 * step_d;

            for (int m = 0; m < kMaxOrder; m++) {
                eh[static_cast<size_t>(m)] = std::clamp(eh[static_cast<size_t>(m)], -e_lim, e_lim);
            }

            for (int i = 0; i < n; i++) {
                double const x = clean_src[i];
                int64_t q = 0;
                if (b == 0) {
                    q = std::clamp(static_cast<int64_t>(std::llround(x)), pcm_min, pcm_max_full);
                    eh.fill(0.0);
                } else if (active_ord == 0) {
                    int64_t const idx = static_cast<int64_t>(std::llround(x * inv_step));
                    q = std::clamp(idx * step_i, q_min, q_max);
                    eh.fill(0.0);
                } else {
                    double fb = 0.0;
                    for (int m = 0; m < active_ord; m++) {
                        fb += a[static_cast<size_t>(m)] * eh[static_cast<size_t>(m)];
                    }
                    double const u = x + fb;
                    int64_t const idx = static_cast<int64_t>(std::llround(u * inv_step));
                    int64_t const q_unclamped = idx * step_i;
                    q = std::clamp(q_unclamped, q_min, q_max);

                    double err = static_cast<double>(q) - u;
                    if (q != q_unclamped) err = std::clamp(err, -e_lim, e_lim);
                    for (int m = kMaxOrder - 1; m > 0; m--) {
                        eh[static_cast<size_t>(m)] = eh[static_cast<size_t>(m - 1)];
                    }
                    eh[0] = err;
                }
                q_out[static_cast<size_t>(i)] = static_cast<int32_t>(q);
                q_shifted_out[static_cast<size_t>(i)] = static_cast<int32_t>(q >> b);
            }
        };

        // RD-select between (raw vs WOLA) x (flat vs minimum-phase noise-shaped) per channel
        // using TAK's exact piecewise LPC bit estimator.
        // - Prevents WOLA LPF from ever causing Gibbs overshoot or increasing TAK bitrate on
        //   hard-clipped signals (only accepts WOLA if it saves >= 3% estimated TAK bits).
        // - Prevents noise shaping from wasting bits injecting ultrasonic noise on band-limited
        //   hi-res audio, while enabling noise shaping whenever it cuts bitrate OR improves
        //   in-band perceptual masking at <= 1.5% bitrate cost.
        std::vector<std::vector<int32_t>> chosen_q(static_cast<size_t>(ch_cnt));
        std::vector<int> chosen_b(static_cast<size_t>(ch_cnt), 0);
        std::vector<const double *> chosen_src(static_cast<size_t>(ch_cnt), nullptr);
        std::vector<int32_t> cand_q;
        std::vector<int32_t> cand_qs;
        std::vector<int32_t> flat_q;
        std::vector<int32_t> flat_qs;
        std::array<double, kMaxOrder> zero_a{};
        zero_a.fill(0.0);

        for (int ch = 0; ch < ch_cnt; ch++) {
            if (is_silent[static_cast<size_t>(ch)]) continue;

            const double *raw_src = ext_in[static_cast<size_t>(ch)].data() + hop_;
            const double *wola_src = ext_out[static_cast<size_t>(ch)].data() + hop_;
            auto &st = ch_state_[static_cast<size_t>(ch)];

            int const b_sh = shifts[static_cast<size_t>(ch)];
            int const b_fl = shifts_flat[static_cast<size_t>(ch)];
            bool has_shaper = false;
            for (int m = 0; m < params_.shape_order; m++) {
                if (std::abs(shapers[static_cast<size_t>(ch)][static_cast<size_t>(m)]) > 1e-12) {
                    has_shaper = true;
                    break;
                }
            }

            // Pick best quantization for a given source buffer, including optional
            // Perceptual Predictive Dead-Zone (PPNSQ) to recover fractional shift bits
            // and 5.8 ms intra-frame temporal masking (RD-verified against TAK LPC).
            auto eval_source = [&](const double *src, std::vector<int32_t> &best_q, int &best_b,
                                   std::array<double, kMaxOrder> &best_eh, double &best_cost) {
                std::array<double, kMaxOrder> eh_fl{};
                quantize_channel(src, b_fl, zero_a, eh_fl, flat_q, flat_qs);
                double const cost_fl = estimate_piecewise_lpc_bits(flat_qs.data(), n);

                best_q = flat_q;
                best_b = b_fl;
                best_eh.fill(0.0);
                best_cost = cost_fl;

                if (has_shaper && (b_sh > b_fl || (b_sh == b_fl && b_sh > 0 && sample_rate_ <= 56000))) {
                    std::array<double, kMaxOrder> eh_sh = st.err_hist;
                    quantize_channel(src, b_sh, shapers[static_cast<size_t>(ch)], eh_sh, cand_q, cand_qs);
                    double const cost_sh = estimate_piecewise_lpc_bits(cand_qs.data(), n);
                    bool const prefer_shaped =
                        (b_sh > b_fl) ? (cost_sh < cost_fl - 16.0) : (cost_sh <= cost_fl * 1.015);
                    if (prefer_shaped) {
                        best_q = cand_q;
                        best_b = b_sh;
                        best_eh = eh_sh;
                        best_cost = cost_sh;
                    }
                }

                // Causal 3-hop Perceptual Predictive Residual Dead-Zone (PPNSQ):
                // - Uses causal 3-hop minimum (h0-1, h0, h1) so NO upcoming transient can
                //   raise tau ahead of an onset (strict zero pre-echo).
                // - In transparent mode (q==3), activates ONLY on strong intra-frame loudness
                //   bursts (rel_ratio >= 2.5) so quiet/stationary passages keep pristine NMR;
                //   in compact/standard modes (q<=2), shrinks sub-threshold AR residuals across
                //   all hops with excess masking headroom, strictly RD-gated by TAK LPC cost.
                if (params_.deadzone_scale > 0.0 && n >= 64) {
                    int const b_dz = best_b;
                    int64_t const step_i = 1LL << b_dz;
                    double const step_d = static_cast<double>(step_i);
                    double const inv_step = 1.0 / step_d;
                    double const inv_step2 = inv_step * inv_step;
                    double const dz2 = params_.deadzone_scale * params_.deadzone_scale;
                    double const tau_cap = (quality_ <= 1) ? 10.0 : ((quality_ == 2) ? 6.0 : 1.75);

                    const auto &hm = hop_min_m[static_cast<size_t>(ch)];
                    double frame_min_h = std::numeric_limits<double>::infinity();
                    for (int h = 0; h < num_hops; h++) {
                        if (hm[static_cast<size_t>(h)] > 0.0 && hm[static_cast<size_t>(h)] < frame_min_h) {
                            frame_min_h = hm[static_cast<size_t>(h)];
                        }
                    }
                    if (!std::isfinite(frame_min_h)) frame_min_h = 0.0;

                    std::vector<double> tau_buf(static_cast<size_t>(n), 0.0);
                    double max_tau = 0.0;
                    for (int i = 0; i < n; i++) {
                        // Hop h0-1 ends at h0*hop_ <= i (strictly causal), preventing pre-echo.
                        int const h0 = std::min(num_hops - 1, i / hop_);
                        int const hp = std::max(0, h0 - 1);
                        int const h1 = std::min(num_hops - 1, h0 + 1);
                        double const min_h = std::min(
                            {hm[static_cast<size_t>(hp)], hm[static_cast<size_t>(h0)], hm[static_cast<size_t>(h1)]});
                        if (quality_ >= 3) {
                            double const rel_ratio = (frame_min_h > 0.0) ? (min_h / frame_min_h) : 1.0;
                            if (rel_ratio < 2.5) continue;
                        }
                        double const local_var = min_h * var_scale;
                        double const excess = local_var * dz2 * inv_step2 - (1.0 / 12.0);
                        if (excess > 0.0) {
                            double const tau = std::min(tau_cap, std::sqrt(3.0 * excess));
                            tau_buf[static_cast<size_t>(i)] = tau;
                            if (tau > max_tau) max_tau = tau;
                        }
                    }

                    if (max_tau >= 0.25) {
                        // Fit a fast order-12 AR predictor on shifted src[0..n-1].
                        constexpr int kArOrd = 12;
                        std::vector<double> x_s(static_cast<size_t>(n));
                        for (int i = 0; i < n; i++) x_s[static_cast<size_t>(i)] = src[i] * inv_step;

                        double r_ar[kArOrd + 1]{};
                        for (int k = 0; k <= kArOrd; k++) {
                            double acc = 0.0;
                            for (int i = k; i < n; i++) {
                                acc += x_s[static_cast<size_t>(i)] * x_s[static_cast<size_t>(i - k)];
                            }
                            r_ar[k] = acc;
                        }
                        r_ar[0] *= 1.0005;
                        double a_ar[kArOrd]{};
                        int const ar_ord = levinson_whiten(r_ar, kArOrd, a_ar);

                        if (ar_ord >= 2) {
                            int64_t const q_min_s = pcm_min >> b_dz;
                            int64_t const q_max_s =
                                (b_dz > 0) ? (((1LL << (bps_ - 1)) - step_i) >> b_dz) : pcm_max_full;
                            std::vector<int32_t> dz_q(static_cast<size_t>(n));
                            std::vector<int32_t> dz_qs(static_cast<size_t>(n));

                            for (int i = 0; i < n; i++) {
                                double const xi = x_s[static_cast<size_t>(i)];
                                int64_t qs = 0;
                                if (i < ar_ord) {
                                    qs = std::clamp(static_cast<int64_t>(std::llround(xi)), q_min_s, q_max_s);
                                } else {
                                    double pred = 0.0;
                                    for (int k = 0; k < ar_ord; k++) {
                                        pred -= a_ar[k] * static_cast<double>(dz_qs[static_cast<size_t>(i - 1 - k)]);
                                    }
                                    double const r_true = xi - pred;
                                    double const tau = tau_buf[static_cast<size_t>(i)];
                                    double r_q = r_true;
                                    if (tau > 0.0) {
                                        if (std::abs(r_true) <= tau) {
                                            r_q = 0.0;
                                        } else {
                                            r_q = (r_true > 0.0) ? (r_true - tau) : (r_true + tau);
                                        }
                                    }
                                    double q_cand = std::clamp(pred + r_q, xi - (tau + 0.51), xi + (tau + 0.51));
                                    qs = std::clamp(static_cast<int64_t>(std::llround(q_cand)), q_min_s, q_max_s);
                                }
                                dz_qs[static_cast<size_t>(i)] = static_cast<int32_t>(qs);
                                dz_q[static_cast<size_t>(i)] = static_cast<int32_t>(qs * step_i);
                            }

                            double const cost_dz = estimate_piecewise_lpc_bits(dz_qs.data(), n);
                            if (cost_dz < best_cost - 48.0) {
                                best_q = std::move(dz_q);
                                best_b = b_dz;
                                best_eh.fill(0.0);
                                best_cost = cost_dz;
                            }
                        }
                    }
                }
            };

            std::vector<int32_t> raw_best_q;
            int raw_best_b = 0;
            std::array<double, kMaxOrder> raw_best_eh{};
            double raw_best_cost = 0.0;
            eval_source(raw_src, raw_best_q, raw_best_b, raw_best_eh, raw_best_cost);

            if (params_.enable_spectral) {
                std::vector<int32_t> wola_best_q;
                int wola_best_b = 0;
                std::array<double, kMaxOrder> wola_best_eh{};
                double wola_best_cost = 0.0;
                eval_source(wola_src, wola_best_q, wola_best_b, wola_best_eh, wola_best_cost);

                // Only accept WOLA spectral pruning on frames where it genuinely saves >= 3% TAK bits.
                if (wola_best_cost < raw_best_cost * 0.97) {
                    st.err_hist = wola_best_eh;
                    chosen_q[static_cast<size_t>(ch)] = std::move(wola_best_q);
                    chosen_b[static_cast<size_t>(ch)] = wola_best_b;
                    chosen_src[static_cast<size_t>(ch)] = wola_src;
                    continue;
                }
            }

            st.err_hist = raw_best_eh;
            chosen_q[static_cast<size_t>(ch)] = std::move(raw_best_q);
            chosen_b[static_cast<size_t>(ch)] = raw_best_b;
            chosen_src[static_cast<size_t>(ch)] = raw_src;
        }

        // Stage E: Joint-Stereo Correlated Difference Quantization (stereo frames only).
        // Quantizes the difference D = src_tgt - Q_ref using tgt_ch's own safe masking shift
        // and shaper/dead-zone, reconstructing Q_tgt = Q_ref + D_q. Because Q_tgt - src_tgt
        // == D_q - D, error never accumulates from Q_ref while TAK's stereo Side channel
        // avoids independent L/R quantization noise widening (+3 dB) and compresses smaller.
        if (ch_cnt == 2 && !is_silent[0] && !is_silent[1] && stereo_corr > 0.35 && n >= 64 &&
            chosen_src[0] != nullptr && chosen_src[1] != nullptr) {
            int const b_com = std::min(chosen_b[0], chosen_b[1]);
            std::vector<int32_t> l_sh(static_cast<size_t>(n));
            std::vector<int32_t> r_sh(static_cast<size_t>(n));
            std::vector<int32_t> d_sh(static_cast<size_t>(n));
            for (int i = 0; i < n; i++) {
                l_sh[static_cast<size_t>(i)] = chosen_q[0][static_cast<size_t>(i)] >> b_com;
                r_sh[static_cast<size_t>(i)] = chosen_q[1][static_cast<size_t>(i)] >> b_com;
                d_sh[static_cast<size_t>(i)] =
                    (chosen_q[1][static_cast<size_t>(i)] - chosen_q[0][static_cast<size_t>(i)]) >> b_com;
            }
            double const c_l = estimate_piecewise_lpc_bits(l_sh.data(), n);
            double const c_r = estimate_piecewise_lpc_bits(r_sh.data(), n);
            double const c_d = estimate_piecewise_lpc_bits(d_sh.data(), n);
            double const ind_cost = std::min(c_l + c_r, std::min(c_l, c_r) + c_d);

            int const ref_ch =
                (chosen_b[0] < chosen_b[1]) ? 0 : ((chosen_b[1] < chosen_b[0]) ? 1 : (c_l <= c_r ? 0 : 1));
            int const tgt_ch = 1 - ref_ch;
            int const b_ref = chosen_b[static_cast<size_t>(ref_ch)];
            int const b_tgt_sh = shifts[static_cast<size_t>(tgt_ch)];
            int const b_tgt_fl = shifts_flat[static_cast<size_t>(tgt_ch)];

            if (b_tgt_sh > 0 || b_tgt_fl > 0) {
                std::vector<double> d_target(static_cast<size_t>(n));
                const auto &q_ref = chosen_q[static_cast<size_t>(ref_ch)];
                const double *src_t = chosen_src[static_cast<size_t>(tgt_ch)];
                for (int i = 0; i < n; i++) {
                    d_target[static_cast<size_t>(i)] = src_t[i] - static_cast<double>(q_ref[static_cast<size_t>(i)]);
                }

                int64_t const q_max_t = ((1LL << (bps_ - 1)) - (1LL << b_ref));
                std::vector<int32_t> best_qt(static_cast<size_t>(n));
                int best_j_b = b_ref;
                double best_j_cost = std::numeric_limits<double>::infinity();

                auto test_diff_cand = [&](const std::vector<int32_t> &dq, int b_cand) {
                    int const b_j = std::min(b_ref, b_cand);
                    std::vector<int32_t> qt(static_cast<size_t>(n));
                    std::vector<int32_t> ds(static_cast<size_t>(n));
                    for (int i = 0; i < n; i++) {
                        int64_t const v = std::clamp<int64_t>(static_cast<int64_t>(q_ref[static_cast<size_t>(i)]) +
                                                                  static_cast<int64_t>(dq[static_cast<size_t>(i)]),
                                                              pcm_min, q_max_t);
                        qt[static_cast<size_t>(i)] = static_cast<int32_t>(v);
                        ds[static_cast<size_t>(i)] =
                            static_cast<int32_t>((v - static_cast<int64_t>(q_ref[static_cast<size_t>(i)])) >> b_j);
                    }
                    double const c_ref = (ref_ch == 0) ? c_l : c_r;
                    double const j_cost = c_ref + estimate_piecewise_lpc_bits(ds.data(), n);
                    if (j_cost < best_j_cost) {
                        best_j_cost = j_cost;
                        best_qt = std::move(qt);
                        best_j_b = b_j;
                    }
                };

                // Candidate 1a: noise-shaped quantization of D_target at its safe shaped shift b_tgt_sh.
                std::array<double, kMaxOrder> eh_d{};
                std::vector<int32_t> dq_buf, dqs_buf;
                if (b_tgt_sh >= b_ref && b_tgt_sh > 0) {
                    quantize_channel(d_target.data(), b_tgt_sh, shapers[static_cast<size_t>(tgt_ch)], eh_d, dq_buf,
                                     dqs_buf);
                    test_diff_cand(dq_buf, b_tgt_sh);
                }

                // Candidate 1b: flat quantization of D_target strictly at its flat-safe shift b_tgt_fl.
                if (b_tgt_fl >= b_ref && b_tgt_fl > 0) {
                    eh_d.fill(0.0);
                    quantize_channel(d_target.data(), b_tgt_fl, zero_a, eh_d, dq_buf, dqs_buf);
                    test_diff_cand(dq_buf, b_tgt_fl);
                }

                // Candidate 2 (compact/standard modes q<=2): causal 3-hop dead-zone on D_target
                // at flat-safe shift b_tgt_fl collapses masked stereo Side residuals toward zero.
                if (quality_ <= 2 && params_.deadzone_scale > 0.0 && b_tgt_fl >= b_ref) {
                    int64_t const step_i = 1LL << b_tgt_fl;
                    double const step_d = static_cast<double>(step_i);
                    double const inv_step = 1.0 / step_d;
                    double const inv_step2 = inv_step * inv_step;
                    double const dz2 = params_.deadzone_scale * params_.deadzone_scale;
                    double const tau_cap = (quality_ <= 1) ? 10.0 : 6.0;
                    const auto &hm = hop_min_m[static_cast<size_t>(tgt_ch)];
                    std::vector<int32_t> dq_dz(static_cast<size_t>(n));
                    bool any_tau = false;
                    for (int i = 0; i < n; i++) {
                        int const h0 = std::min(num_hops - 1, i / hop_);
                        int const hp = std::max(0, h0 - 1);
                        int const h1 = std::min(num_hops - 1, h0 + 1);
                        double const min_h = std::min(
                            {hm[static_cast<size_t>(hp)], hm[static_cast<size_t>(h0)], hm[static_cast<size_t>(h1)]});
                        double const excess = (min_h * var_scale) * dz2 * inv_step2 - (1.0 / 12.0);
                        double const tau = (excess > 0.0) ? std::min(tau_cap, std::sqrt(3.0 * excess)) : 0.0;
                        double const xi = d_target[static_cast<size_t>(i)] * inv_step;
                        double q_s = xi;
                        if (tau > 0.25) {
                            any_tau = true;
                            if (std::abs(xi) <= tau)
                                q_s = 0.0;
                            else
                                q_s = (xi > 0.0) ? (xi - tau) : (xi + tau);
                        }
                        int64_t const qi = static_cast<int64_t>(std::llround(q_s)) * step_i;
                        dq_dz[static_cast<size_t>(i)] = static_cast<int32_t>(std::clamp(qi, pcm_min, pcm_max_full));
                    }
                    if (any_tau) test_diff_cand(dq_dz, b_tgt_fl);
                }

                if (best_j_cost < ind_cost - 96.0) {
                    chosen_q[static_cast<size_t>(tgt_ch)] = std::move(best_qt);
                    chosen_b[static_cast<size_t>(tgt_ch)] = best_j_b;
                }
            }
        }

        // Stage F: Lossless-Better Guard (§5.12).
        // Uses edge-unbiased order-8 Burg prediction error variance (zero windowing
        // boundary bias on pure sinusoids) to detect ultra-predictable signals where
        // quantization/dither saves negligible bits while inflating .takc.
        {
            struct BurgMetrics {
                double residual_var = 0.0;
                double est_bits = 0.0;
            };
            auto exact_burg8 = [&](const int32_t *x, int len) -> BurgMetrics {
                if (len < 32) return {0.0, 0.0};
                constexpr int P = 8;
                std::vector<double> f(static_cast<size_t>(len));
                std::vector<double> b_arr(static_cast<size_t>(len));
                double E = 0.0;
                for (int i = 0; i < len; i++) {
                    double const v = static_cast<double>(x[i]);
                    f[static_cast<size_t>(i)] = v;
                    b_arr[static_cast<size_t>(i)] = v;
                    E += v * v;
                }
                E /= static_cast<double>(len);
                if (E <= 1e-12) return {0.0, 0.0};
                for (int m = 1; m <= P; m++) {
                    double num = 0.0, den = 0.0;
                    for (int i = m; i < len; i++) {
                        double const fi = f[static_cast<size_t>(i)];
                        double const bi = b_arr[static_cast<size_t>(i - 1)];
                        num += fi * bi;
                        den += fi * fi + bi * bi;
                    }
                    if (den <= 1e-18) break;
                    double const k = -2.0 * num / den;
                    if (!std::isfinite(k) || std::abs(k) >= 1.0) break;
                    for (int i = len - 1; i >= m; i--) {
                        double const fi = f[static_cast<size_t>(i)];
                        double const bi = b_arr[static_cast<size_t>(i - 1)];
                        f[static_cast<size_t>(i)] = fi + k * bi;
                        b_arr[static_cast<size_t>(i)] = bi + k * fi;
                    }
                    E *= (1.0 - k * k);
                    if (E <= 0.0833) break;
                }
                // Integer residual coding cannot go below ~1.25 bits/sample for non-zero
                // prediction errors (even when sub-LSB variance approaches 0.0833).
                double const var = std::max(0.25, E);
                double const bps = std::max(1.25, 0.5 * takx::det::det_log2(var) + 2.05);
                return {E, static_cast<double>(len) * bps};
            };

            std::vector<int32_t> q_sh_buf(static_cast<size_t>(n));
            for (int ch = 0; ch < ch_cnt; ch++) {
                if (is_silent[static_cast<size_t>(ch)]) continue;
                int const b = chosen_b[static_cast<size_t>(ch)];
                const auto &qv = chosen_q[static_cast<size_t>(ch)];
                for (int i = 0; i < n; i++) q_sh_buf[static_cast<size_t>(i)] = qv[static_cast<size_t>(i)] >> b;
                BurgMetrics const orig_m = exact_burg8(cur[static_cast<size_t>(ch)].data(), n);
                BurgMetrics const lossy_m = exact_burg8(q_sh_buf.data(), n);
                double const min_gain = std::max(64.0, 0.10 * orig_m.est_bits);
                if (orig_m.residual_var <= 4.0 || lossy_m.est_bits >= orig_m.est_bits - min_gain) {
                    chosen_q[static_cast<size_t>(ch)] = cur[static_cast<size_t>(ch)];
                    chosen_b[static_cast<size_t>(ch)] = 0;
                }
            }
        }

        // Write quantized output & accumulate statistics.
        double const inv_fs = 1.0 / full_scale_;
        for (int ch = 0; ch < ch_cnt; ch++) {
            stats_.channel_frames++;
            auto &dst = cur[static_cast<size_t>(ch)];
            if (is_silent[static_cast<size_t>(ch)]) continue;

            stats_.sum_shift_bits += static_cast<double>(chosen_b[static_cast<size_t>(ch)]);
            const auto &q_vec = chosen_q[static_cast<size_t>(ch)];
            for (int i = 0; i < n; i++) {
                double const orig = static_cast<double>(dst[static_cast<size_t>(i)]);
                int32_t const q = q_vec[static_cast<size_t>(i)];
                dst[static_cast<size_t>(i)] = q;
                double const on = orig * inv_fs;
                double const en = (static_cast<double>(q) - orig) * inv_fs;
                stats_.sum_signal_sq += on * on;
                stats_.sum_error_sq += en * en;
            }
        }
    }
} // namespace takx
