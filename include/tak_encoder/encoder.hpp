// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/include/tak_encoder/encoder.hpp
#ifndef TAK_ENCODER_ENCODER_HPP
#define TAK_ENCODER_ENCODER_HPP

#include "tak_encoder/bitstream_writer.hpp"
#include <cstdint>
#include <fstream>
#include <functional>
#include <iostream>
#include <istream>
#include <map>
#include <ostream>
#include <span>
#include <string>
#include <vector>

namespace takenc {
    struct CParam {
        int8_t init;
        uint32_t escape;
        uint32_t scale;
        uint32_t aescape;
        uint32_t bias;
    };

    extern const CParam xcodes[50];

    /**
     * @brief configuration object for the TAK encoder.
     * contains parameters for compression ratio, speed, multithreading, and CLI behaviors.
     */
    struct EncoderConfig {
        int max_lpc_mode = 50;            // max entropy mode to evaluate (1..50)
        int max_filter_order_idx = 6;     // max filter order index to test (0..14)
        bool test_filters = true;         // whether to test predictors at all
        bool max_compression = false;     // whether to perform quantized PARCOR refinement
        bool test_subframe_splits = true; // whether to search subframe splits
        int max_frame_lpc_mode = 3;       // max frame-level differencing mode (0..3)
        int preset = 2;                   // base preset 0..4 (or 5 for legacy -p5)
        int eval_level = 0;               // evaluation level: 0=normal, 1=extra (-p#e), 2=max (-p#m/-pMax)
        int refinement_passes = 0;        // quantized PARCOR coordinate-descent passes (0..2)
        int refinement_taps = 0;          // number of leading PARCOR taps to refine
        bool try_burg = true;             // also evaluate Burg PARCOR estimator
        bool try_tukey = false;           // also evaluate Tukey-windowed autocorrelation
        bool try_size7 = true;            // evaluate 7-bit predictor quantization in addition to 6-bit
        bool try_mc_decorr = true;        // evaluate multichannel decorrelation for >2 channels
        bool fast_split_screen = false;   // internal: use minimal split set while ranking frame modes
        bool deep_polish = true;          // internal: run cut refinement, extra estimators, and tap/RD polish
        int exact_frame_candidates = 2;   // top (lpc_mode, decorr) candidates to price exactly
        bool write_ape_tag = true;
        std::map<std::string, std::string> ape_tags;

        // Optional psychoacoustic lossy mode (100% TAK 2.3.3 bitstream compatible):
        // -1 = lossless (default), 0..5 = perceptual lossy quality (0=Compact .. 5=Audiophile)
        int lossy_quality = -1;
        // Hybrid mode: when true with lossy_quality >= 0, also writes a .takc correction
        // sidecar file containing the exact modular residual for bit-exact lossless restore.
        bool write_correction = false;
        std::string correction_file;

        // Exhaustive entropy search: evaluates every valid entropy mode (1..max_lpc_mode)
        // in both single-mode and partitioned DP residue coding instead of heuristic windows.
        bool exact_entropy_search = false;

        // Decoder-complexity-constrained rate-complexity optimization:
        //   J = bits + decode_complexity_lambda * filter_order * (subframe_samples / 1024)
        // 0.0 = pure minimum size (default). max_decode_taps > 0 enforces a hard tap cap.
        double decode_complexity_lambda = 0.0;
        int max_decode_taps = 0;

        // Random access & archival guarantees:
        bool write_seek_table = false;   // Emit CRC-24-protected SeekTable (0x02) metadata block
        int seek_interval_frames = 4;    // Seek entry spacing in frames (~1s at 250ms/frame)
        bool require_exact_file = false; // Strict archival: fail if full WAV byte-identity cannot be preserved

        // CLI parity options
        int threads = 0;            // 0 = auto (up to 8 CPU cores on multi-frame streams; 1 = single-threaded)
        int frame_size_limit = 0;   // 0 means default
        int wave_metadata_mode = 1; // 0=disable, 1=default max size (1 MiB), 46..1048576=custom max size
        bool write_md5 = false;
        bool ignore_header_size = false;
        bool verify = false;
        bool overwrite = false;
        bool silent = false;
        bool wait_on_exit = false;
    };

    /**
     * @brief result object returned by the encoding functions.
     */
    struct EncodeResult {
        std::string md5;
        std::string orig_md5; // Original lossless PCM MD5 when hybrid .takc correction is written
        bool lossy = false;
        bool has_correction = false;
        bool exact_file_reconstructible = false; // true iff full original WAV header+tail preserved verbatim
        uint64_t unstored_wave_bytes = 0;        // bytes after the audio that did not fit into the metadata
        uint64_t total_samples = 0;
        uint64_t total_frames = 0;
        double avg_shift_bits = 0.0;
        double snr_db = 0.0;
    };

    using ProgressCallback = std::function<void(int64_t processed, int64_t total)>;

    /**
     * @brief main encoder class for TAK audio files.
     * compresses PCM audio samples into TAK bitstreams.
     */
    class Encoder {
      public:
        Encoder() = default;

        // Thread-local RAII guard configuring entropy search bounds (max_lpc_mode, exhaustive).
        struct ScopedEntropyOptions {
            int prev_max_mode;
            bool prev_exhaustive;
            ScopedEntropyOptions(int max_mode, bool exhaustive) noexcept;
            ~ScopedEntropyOptions() noexcept;
            ScopedEntropyOptions(const ScopedEntropyOptions &) = delete;
            ScopedEntropyOptions &operator=(const ScopedEntropyOptions &) = delete;
        };

        static void encode_segment(int mode, const int32_t *data, int len, BitStreamWriter &bw);

        static int calc_bits_needed(int mode, const int32_t *data, int len);

        // Finds the lowest-cost single entropy mode (0..50) and returns its
        // bit cost excluding the 7-bit block header.
        static int best_single_mode(const int32_t *data, int len, int &best_mode_out);

        // One coding decision for a block of residuals. Either a single entropy
        // mode covers the whole block (partitioned == false), or the block is
        // split into uval-sized windows whose modes are coded as a delta chain
        // (the format's partitioned-residue path). cost is the exact number of
        // bits the writer will emit, header included.
        struct ResiduesPlan {
            bool partitioned;
            int cost;
            std::vector<int> modes; // one entry per window when partitioned
        };

        static ResiduesPlan plan_residues(const int32_t *data, int length, int uval);

        static void write_residues(const int32_t *data, int length, int uval, BitStreamWriter &bw);

        static EncodeResult encode_file(const char *in_file, const char *out_file, const EncoderConfig &cfg,
                                        const ProgressCallback &progress = nullptr);

        // Throws when encode_file() would refuse this WAV file because of its header or length, or because
        // cfg.require_exact_file cannot be met. Reads no audio.
        static void check_wav_input(std::istream &is, const EncoderConfig &cfg);

        /**
         * @brief encodes WAV PCM data from an input stream into a TAK output stream.
         * @param is input stream containing the raw WAV file.
         * @param os output stream where the TAK bitstream will be written.
         * @param cfg encoder configuration parameters.
         * @param progress optional callback function for reporting progress.
         * @return struct containing the final MD5 hash.
         */
        static EncodeResult encode_stream(std::istream &is, std::ostream &os, const EncoderConfig &cfg,
                                          const ProgressCallback &progress = nullptr, std::ostream *corr_os = nullptr);
    };
} // namespace takenc

#endif // TAK_ENCODER_ENCODER_HPP
