// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_CODEC_HPP
#define TAKX_CODEC_HPP

#include "takx/version.hpp"
#include <array>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <map>
#include <span>
#include <string>
#include <vector>

namespace takx {

    enum class SampleFormat : uint8_t {
        Int8 = 0,
        Int16 = 1,
        Int24 = 2,
        Int32 = 3,
        Float32 = 4,
        Float64 = 5,
    };

    [[nodiscard]] inline int format_bits_per_sample(SampleFormat fmt) noexcept {
        switch (fmt) {
        case SampleFormat::Int8:
            return 8;
        case SampleFormat::Int16:
            return 16;
        case SampleFormat::Int24:
            return 24;
        case SampleFormat::Int32:
            return 32;
        case SampleFormat::Float32:
            return 32;
        case SampleFormat::Float64:
            return 64;
        default:
            return 16;
        }
    }

    [[nodiscard]] inline const char *format_name(SampleFormat fmt) noexcept {
        switch (fmt) {
        case SampleFormat::Int8:
            return "8-bit integer PCM";
        case SampleFormat::Int16:
            return "16-bit integer PCM";
        case SampleFormat::Int24:
            return "24-bit integer PCM";
        case SampleFormat::Int32:
            return "32-bit integer PCM";
        case SampleFormat::Float32:
            return "32-bit IEEE-754 float PCM";
        case SampleFormat::Float64:
            return "64-bit IEEE-754 float PCM";
        default:
            return "unknown";
        }
    }

    // Called on the calling thread after each frame. `total_samples` is 0 while the length is unknown.
    using TakxProgress = std::function<void(uint64_t done_samples, uint64_t total_samples)>;

    struct TakxConfig {
        int preset = 2;                        // 0 (fast) .. 4 (max compression)
        bool extra_search = false;             // -p#e / -p#m extra evaluation depth
        bool max_compression = false;          // -p#m / -pMax / -p5 maximum evaluation depth
        int threads = 0;                       // 0 = auto, 1 = single-threaded, >1 = explicit
        double decode_complexity_lambda = 0.0; // bits penalty per tap per 1024 samples (J = B + lambda * C_d)
        int max_decode_taps = 0;               // 0 = preset default; >0 = hard cap on total predictor taps/sample
        bool write_seek_table = true;          // append 64-bit O(1) SeekTable chunk
        bool write_md5 = true;                 // compute & embed canonical PCM MD5 in footer
        int wave_metadata_mode = 1;            // 0 = none, 1 = preserve WAV/RF64 head+tail metadata
        bool require_exact_file = false;       // --strict-archival: fail unless exact WAV/RF64 roundtrip guaranteed
        bool enable_pitch = true;              // Stage 2: fractional-delay long-range pitch predictor (LTP)
        bool enable_sparse = true;             // Stage 3: greedy OMP sparse long-lag LPC
        bool enable_nlms = true;               // Stage 4: backward-adaptive cascaded integer NLMS (temporal + cross-ch)
        bool enable_adaptive_frames = true;    // content-adaptive variable frame segmentation
        bool ignore_header_size = false;       // allow streaming WAV headers with 0xFFFFFFFF data length
        int lossy_quality = -1;                // -1 = lossless; 0..5 = psychoacoustic perceptual quantization
        bool write_correction = false;         // with lossy_quality >= 0, emit .takxc lossless restoration sidecar
        std::string correction_file;           // optional explicit .takxc output path
        std::map<std::string, std::string> tags; // UTF-8 metadata tags (-tt key=value)
        TakxProgress progress;
    };

    struct SeekEntry {
        uint64_t start_sample = 0;
        uint64_t file_offset = 0;
        uint32_t n_samples = 0;
    };

    struct TakxStreamInfo {
        uint8_t version = 2;
        uint8_t flags = 0;
        SampleFormat format = SampleFormat::Int16;
        uint8_t bits_per_sample = 16;
        uint32_t sample_rate = 44100;
        uint16_t channels = 2;
        uint32_t channel_mask = 0;
        uint64_t total_samples = 0;
        uint64_t total_frames = 0;
        uint64_t seek_table_offset = 0;
        uint64_t trailing_bytes = 0; // bytes after the footer; decoding ignores them. 0 for stdin.
        bool has_wave_meta = false;
        bool has_seek_table = false;
        bool has_md5 = false;
        bool exact_file_reconstructible = false;
        bool has_tags = false;
        bool is_lossy = false;
        uint8_t lossy_quality = 0;
        std::array<uint8_t, 16> md5{};
        std::vector<SeekEntry> seek_table;
        std::map<std::string, std::string> tags;
    };

    struct EncoderWorkCounter {
        uint64_t lpc_search_macs = 0;          // Burg/YW/Cov-IRLS/DP-split/LTP/Sparse + forward LPC search MACs
        uint64_t parcor_polish_macs = 0;       // Coordinate-descent PARCOR polish & 4-tap group-width squeeze MACs
        uint64_t nlms_macs = 0;                // Cascaded Huber-NLMS search MACs (2 * T * samples processed)
        uint64_t decorr_macs = 0;              // Stereo/forest cross-channel FIR fitting & prewhitening MACs
        uint64_t lpc_candidates = 0;           // Forward LPC candidate evaluations in fit_subframe_model
        uint64_t parcor_polish_candidates = 0; // Forward LPC evaluations in polish_parcor_codes
        uint64_t nlms_candidates = 0;          // Huber-NLMS candidate runs (full or prefix)
        uint64_t rans_candidates = 0;          // Full residual-coder trial encodes (FastRans16 / Rans1Ctx / Rice)
        uint64_t rans_eval_samples = 0;        // Total residual samples encoded across residual trial encodes
        uint64_t rans_plan_calls = 0; // Residual planner/estimator invocations (plan_fast_rans16 / quick_ggd / etc.)
        uint64_t rans_plan_ops = 0;   // Deterministic planning sample/histogram/DP evaluation operations

        [[nodiscard]] constexpr uint64_t total_macs() const noexcept {
            return lpc_search_macs + parcor_polish_macs + nlms_macs + decorr_macs;
        }
        [[nodiscard]] constexpr uint64_t total_candidates() const noexcept {
            return lpc_candidates + parcor_polish_candidates + nlms_candidates + rans_candidates;
        }
        constexpr EncoderWorkCounter &operator+=(const EncoderWorkCounter &o) noexcept {
            lpc_search_macs += o.lpc_search_macs;
            parcor_polish_macs += o.parcor_polish_macs;
            nlms_macs += o.nlms_macs;
            decorr_macs += o.decorr_macs;
            lpc_candidates += o.lpc_candidates;
            parcor_polish_candidates += o.parcor_polish_candidates;
            nlms_candidates += o.nlms_candidates;
            rans_candidates += o.rans_candidates;
            rans_eval_samples += o.rans_eval_samples;
            rans_plan_calls += o.rans_plan_calls;
            rans_plan_ops += o.rans_plan_ops;
            return *this;
        }
        [[nodiscard]] constexpr bool operator==(const EncoderWorkCounter &) const noexcept = default;
    };

    struct TakxEncodeResult {
        std::array<uint8_t, 16> md5{};
        std::array<uint8_t, 16> orig_md5{};
        bool lossy = false;
        bool has_correction = false;
        double avg_shift_bits = 0.0;
        double snr_db = 0.0;
        bool exact_file_reconstructible = false;
        uint64_t total_samples = 0;
        uint64_t total_frames = 0;
        uint64_t input_pcm_bytes = 0;
        uint64_t output_bytes = 0;
        uint64_t correction_bytes = 0;
        double avg_decode_macs = 0.0;
        uint64_t pitch_subframes = 0;
        uint64_t sparse_subframes = 0;
        uint64_t nlms_channels = 0;
        uint64_t delay_fir_frames = 0;
        EncoderWorkCounter enc_work{};
    };

    struct TakxDecodeOptions {
        bool verify_only = false;      // -t mode: decode & verify CRCs + MD5 without writing output
        bool verify_md5 = true;        // validate footer MD5 on full-stream decode
        bool restore_wave_meta = true; // reconstruct exact original WAV/RF64 head+tail when available
        bool has_range = false;        // --seek sample-accurate slice
        uint64_t start_sample = 0;
        bool has_end_sample = false;
        uint64_t end_sample = 0;         // exclusive
        int threads = 0;                 // 0 = auto parallel frame decode, 1 = single-thread, >1 = explicit
        bool ignore_correction = false;  // -noc: ignore adjacent .takxc correction sidecar
        bool require_correction = false; // -c: require .takxc correction sidecar
        bool recover_damaged = false;    // --recover: replace damaged/CRC-failed frames with silence
        std::string correction_file;     // explicit .takxc path from -c=<path>
        TakxProgress progress;
    };

    struct LostRange {
        uint64_t start_sample = 0;
        uint64_t n_samples = 0;
        std::string reason;
    };

    struct TakxDecodeResult {
        TakxStreamInfo info;
        uint64_t decoded_samples = 0;
        uint64_t decoded_frames = 0;
        bool md5_verified = false;
        bool used_correction = false;
        std::array<uint8_t, 16> computed_md5{};
        uint64_t damaged_frames = 0;
        uint64_t lost_samples = 0;
        bool stream_damaged = false;
        std::vector<LostRange> lost_ranges;
    };

    struct FrameStats {
        double decode_macs = 0.0;
        uint32_t pitch_subframes = 0;
        uint32_t sparse_subframes = 0;
        uint32_t nlms_channels = 0;
        bool used_delay_fir = false;
        EncoderWorkCounter enc_work{};
    };

    // Internal frame-level codec primitives (implemented in takx_predictor.cpp).
    namespace detail {
        [[nodiscard]] uint32_t crc32_ieee(const uint8_t *data, size_t len) noexcept;
        [[nodiscard]] uint32_t crc32_chunk(uint8_t type, uint64_t payload_len, const uint8_t *payload) noexcept;

        // Encodes one integer PCM frame (channels x n_samples planar int64_t values).
        [[nodiscard]] std::vector<uint8_t> encode_int_frame(const std::vector<std::vector<int64_t>> &planar,
                                                            int n_samples, const TakxConfig &cfg,
                                                            FrameStats *stats_out = nullptr);

        // Decodes one integer PCM frame into channels x n_samples planar int64_t buffers.
        void decode_int_frame(std::span<const uint8_t> payload, int channels, int n_samples,
                              std::vector<std::vector<int64_t>> &planar_out);

        // Encodes one bit-exact 32-bit IEEE-754 float frame (channels x n_samples raw uint32_t bits).
        [[nodiscard]] std::vector<uint8_t> encode_float32_frame(const std::vector<std::vector<uint32_t>> &raw_bits,
                                                                int n_samples, const TakxConfig &cfg,
                                                                FrameStats *stats_out = nullptr);

        // Decodes one bit-exact 32-bit IEEE-754 float frame back to exact uint32_t bit patterns.
        void decode_float32_frame(std::span<const uint8_t> payload, int channels, int n_samples,
                                  std::vector<std::vector<uint32_t>> &raw_bits_out);

        // Encodes one bit-exact 64-bit IEEE-754 double frame (channels x n_samples raw uint64_t bits).
        [[nodiscard]] std::vector<uint8_t> encode_float64_frame(const std::vector<std::vector<uint64_t>> &raw_bits,
                                                                int n_samples, const TakxConfig &cfg,
                                                                FrameStats *stats_out = nullptr);

        // Decodes one bit-exact 64-bit IEEE-754 double frame back to exact uint64_t bit patterns.
        void decode_float64_frame(std::span<const uint8_t> payload, int channels, int n_samples,
                                  std::vector<std::vector<uint64_t>> &raw_bits_out);
    } // namespace detail

    /**
     * @brief TAK-X (TKX2 / TKXC) whole-file and stream codec facade.
     *
     * Error handling:
     *   All non-noexcept methods throw std::runtime_error on malformed input,
     *   CRC/MD5 failure, unsupported format parameters, or I/O failure.
     *
     * Output atomicity on throw:
     *   encode_file() and decode_file() write to sibling temporary files and
     *   atomically rename them into place only after flush and integrity checks
     *   succeed. On any exception, temporary files are removed and any
     *   pre-existing destination file on disk is left untouched.
     *   encode_stream() and decode_stream() operate on caller-supplied
     *   std::ostream handles and cannot roll back bytes already written to a
     *   non-seekable stream.
     *
     * Thread safety:
     *   All static methods are reentrant and safe to call concurrently from
     *   multiple threads on distinct files/streams (all mutable decode/encode
     *   scratch buffers are per-call or thread_local).
     *
     * ABI & API stability:
     *   takx_core is distributed as a static C++20 library compiled from source;
     *   no binary ABI stability is guaranteed across minor or major releases,
     *   and symbols under takx::detail are internal implementation primitives
     *   subject to change without notice.
     */
    class TakxCodec {
      public:
        // Detects whether a file or 4-byte magic buffer starts with the TAK-X container magic ("TKX2").
        [[nodiscard]] static bool is_takx_magic(const char magic[4]) noexcept;
        [[nodiscard]] static bool is_takx_file(const std::string &path);

        // Encodes WAV/RF64 file (8/16/24/32-bit int PCM or 32/64-bit IEEE float, 1..32 ch, 1..768 kHz).
        static TakxEncodeResult encode_file(const std::string &wav_path, const std::string &takx_path,
                                            const TakxConfig &cfg);

        // Stream-based encoder (supports non-seekable stdin/stdout pipes and optional .takxc correction stream).
        static TakxEncodeResult encode_stream(std::istream &wav_in, std::ostream &takx_out, const TakxConfig &cfg,
                                              uint64_t input_file_size = 0, std::ostream *corr_out = nullptr);

        // Throws when encode_stream() would refuse this WAV/RF64 stream because of its header or length, or because
        // cfg.require_exact_file cannot be met. Reads no audio.
        static void check_wav_input(std::istream &wav_in, uint64_t input_file_size, const TakxConfig &cfg);

        // Decodes or verifies a .takx file (supports O(1) --seek via 64-bit SeekTable and .takxc restoration).
        static TakxDecodeResult decode_file(const std::string &takx_path, const std::string &wav_out_path,
                                            const TakxDecodeOptions &opts = {});

        // Stream-based decoder (O(frame) RAM; parallel WorkerPool frame decode; optional .takxc restoration).
        static TakxDecodeResult decode_stream(std::istream &takx_in, std::ostream *wav_out,
                                              const TakxDecodeOptions &opts = {}, std::istream *corr_in = nullptr);

        // Reads container header + footer + optional tags & seek table metadata (-fi).
        static TakxStreamInfo inspect_file(const std::string &takx_path);
        static TakxStreamInfo inspect_stream(std::istream &takx_in);
    };

} // namespace takx

#endif // TAKX_CODEC_HPP
