// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/tak_encoder.cpp
#include "tak_decoder/constants.hpp"
#include "tak_decoder/seek_index.hpp"
#include "tak_decoder/tak_crc.hpp"
#include "tak_encoder/ape_tag.hpp"
#include "tak_encoder/bitstream_writer.hpp"
#include "tak_encoder/encoder.hpp"
#include "tak_encoder/frame_encoder.hpp"
#include "tak_encoder/md5.hpp"
#include "tak_encoder/wav_reader.hpp"
#include "tak_encoder_internal.hpp"
#include "takx/psycho.hpp"
#include "takx/worker_pool.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace takenc {
    using namespace detail;
    using takx::PsychoacousticProcessor;
    using takx::PsychoStats;
    using takx::WorkerPool;

    // Encodes a WAV stream whose header the caller has already read and
    // validated; every public entry point validates before calling this.
    static EncodeResult encode_stream_impl(std::istream &is, std::ostream &os, WavInfo wav, const EncoderConfig &cfg,
                                           const ProgressCallback &progress, std::ostream *corr_os);

    static constexpr const char *kNotExactFile =
        "Strict archival mode (--strict-archival) requires exact whole-file WAV preservation (requires lossless or "
        "hybrid -c mode, integer PCM, seekable known-length input, and WAV metadata <= -wm limit)";

    // The most bytes around the PCM data of a WAV file that are stored for restoring the file.
    static size_t max_wave_metadata(const EncoderConfig &cfg) {
        return static_cast<size_t>(cfg.wave_metadata_mode == 1 ? 1048576
                                                               : std::clamp(cfg.wave_metadata_mode, 46, 1048576));
    }

    void Encoder::check_wav_input(std::istream &is, const EncoderConfig &cfg) {
        WavInfo const wav = read_wav_header(is, cfg.ignore_header_size, cfg.lossy_quality >= 0);
        if (has_no_audio_samples(wav, is, cfg)) {
            throw std::runtime_error("Input file contains no audio samples");
        }
        if (!cfg.require_exact_file) return;
        is.seekg(0, std::ios::end);
        uint64_t const size = static_cast<uint64_t>(is.tellg());
        if (cfg.ignore_header_size || wav.unknown_length || cfg.wave_metadata_mode == 0 || wav.is_float ||
            (cfg.lossy_quality >= 0 && !cfg.write_correction) || size - wav.data_size > max_wave_metadata(cfg)) {
            throw std::runtime_error(kNotExactFile);
        }
    }

    EncodeResult Encoder::encode_file(const char *wav_path, const char *tak_path, const EncoderConfig &cfg,
                                      const ProgressCallback &progress) {
        bool const use_lossy = (cfg.lossy_quality >= 0);
        if (cfg.write_correction && !use_lossy) {
            throw std::runtime_error("Hybrid correction file (-c) requires -lossy mode");
        }

        std::ifstream is(wav_path, std::ios::binary);
        if (!is) throw std::runtime_error("Could not open WAV file");

        // Validate before any output is created: a rejected input must not
        // truncate or delete a .tak/.takc that is already there.
        WavInfo wav = read_wav_header(is, cfg.ignore_header_size, use_lossy);
        if (cfg.write_correction && wav.is_float) {
            throw std::runtime_error(
                "Hybrid correction file (-c) requires 8/16/24-bit integer PCM input (32-bit float is lossy-only)");
        }
        if (has_no_audio_samples(wav, is, cfg)) {
            throw std::runtime_error("Input file contains no audio samples");
        }

        std::string corr_path;
        if (cfg.write_correction) {
            corr_path = cfg.correction_file.empty() ? (std::string(tak_path) + "c") : cfg.correction_file;
            if (corr_path == std::string(tak_path)) {
                throw std::runtime_error("Hybrid correction file path cannot equal the main TAK output path");
            }
        }

        static std::atomic<uint64_t> tmp_seq{0};
        std::string const tmp_suffix =
            ".tak_tmp_" + std::to_string(++tmp_seq) + "_" +
            std::to_string(static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::string const tmp_tak_path = std::string(tak_path) + tmp_suffix;
        std::string const tmp_corr_path = cfg.write_correction ? (corr_path + tmp_suffix) : std::string{};

        // Write to unique sibling temporary files and rename on success so a failed encode
        // never leaves a partial output or clobbers a pre-existing destination file.
        // The inner block destroys and closes std::ofstream instances before the outer guards
        // remove temporary files during unwinding (no dangling stream pointers).
        struct OutputGuard {
            std::filesystem::path path; // made here: while an exception is thrown, there may be no memory for it
            bool active = true;
            bool committed = false;
            ~OutputGuard() noexcept {
                if (active && !committed && !path.empty()) {
                    std::error_code ec;
                    std::filesystem::remove(path, ec);
                }
            }
        };

        EncodeResult res;
        OutputGuard guard{tmp_tak_path, true, false};
        OutputGuard corr_guard{tmp_corr_path, cfg.write_correction, false};
        {
            std::ofstream os(tmp_tak_path, std::ios::binary | std::ios::trunc);
            if (!os) throw std::runtime_error("Could not open TAK file for writing");

            std::ofstream corr_os;
            if (cfg.write_correction) {
                corr_os.open(tmp_corr_path, std::ios::binary | std::ios::trunc);
                if (!corr_os) throw std::runtime_error("Could not open TAKC correction file for writing");
            }

            res = encode_stream_impl(is, os, std::move(wav), cfg, progress, cfg.write_correction ? &corr_os : nullptr);
            os.flush();
            if (!os) throw std::runtime_error("Failed writing TAK output file");
            if (cfg.write_correction) {
                corr_os.flush();
                if (!corr_os) throw std::runtime_error("Failed writing TAKC correction file");
            }
        }

        std::error_code ec;
        std::filesystem::rename(tmp_tak_path, tak_path, ec);
        if (ec) {
            throw std::runtime_error("Failed to finalize TAK output file '" + std::string(tak_path) +
                                     "': " + ec.message());
        }
        guard.committed = true;
        if (cfg.write_correction) {
            std::filesystem::rename(tmp_corr_path, corr_path, ec);
            if (ec) {
                throw std::runtime_error("Failed to finalize TAKC correction file '" + corr_path +
                                         "': " + ec.message());
            }
            corr_guard.committed = true;
        }
        return res;
    }

    EncodeResult Encoder::encode_stream(std::istream &is, std::ostream &os, const EncoderConfig &cfg,
                                        const ProgressCallback &progress, std::ostream *corr_os) {
        bool const use_lossy = (cfg.lossy_quality >= 0);
        if ((cfg.write_correction || corr_os != nullptr) && !use_lossy) {
            throw std::runtime_error("Hybrid correction file (-c) requires -lossy mode");
        }
        WavInfo wav = read_wav_header(is, cfg.ignore_header_size, use_lossy);
        if ((cfg.write_correction || corr_os != nullptr) && wav.is_float) {
            throw std::runtime_error(
                "Hybrid correction file (-c) requires 8/16/24-bit integer PCM input (32-bit float is lossy-only)");
        }
        if (has_no_audio_samples(wav, is, cfg)) {
            throw std::runtime_error("Input file contains no audio samples");
        }
        return encode_stream_impl(is, os, std::move(wav), cfg, progress, corr_os);
    }

    static EncodeResult encode_stream_impl(std::istream &is, std::ostream &os, WavInfo wav, const EncoderConfig &cfg,
                                           const ProgressCallback &progress, std::ostream *corr_os) {
        int const channels = wav.channels;
        int const bps = wav.bps;
        int const src_bps = (wav.src_bps > 0) ? wav.src_bps : bps;
        int const sample_rate = static_cast<int>(wav.sample_rate);
        int const src_block_align = channels * (src_bps / 8);
        bool const unknown_len = cfg.ignore_header_size || wav.unknown_length;
        int64_t total_samples = static_cast<int64_t>(wav.data_size / static_cast<uint64_t>(src_block_align));
        if (unknown_len) {
            total_samples = 0;
        }

        if (has_no_audio_samples(wav, is, cfg)) {
            throw std::runtime_error("Input file contains no audio samples");
        }
        // Fewer bytes than one sample frame declare zero samples, which would
        // write no frames and then underflow the last-frame offset.
        if (!unknown_len && total_samples == 0) {
            throw std::runtime_error("Input file contains no complete audio samples");
        }
        if (total_samples > kMaxTotalSamples) {
            throw std::runtime_error("Input exceeds TAK 35-bit sample count limit");
        }

        bool const use_lossy = (cfg.lossy_quality >= 0);
        bool const write_corr = (use_lossy && corr_os != nullptr);

        // Probe whether output stream supports random-access patching.
        // Never seek std::cout (pipes on Windows UCRT may report tellp() >= 0
        // before failing on seekp()).
        bool os_seekable = false;
        if (&os != &std::cout) {
            std::streampos const p0 = os.tellp();
            if (os.good() && p0 >= 0) {
                os.seekp(p0);
                if (os.good()) os_seekable = true;
            }
            if (!os_seekable) os.clear();
        }
        if (!os_seekable && unknown_len) {
            throw std::runtime_error("Cannot write unknown-length (-ihs / streaming stdin) stream to non-seekable "
                                     "stdout; write to a file instead");
        }

        size_t corr_base_offset = 0;
        if (write_corr) {
            std::streampos const cp0 = corr_os->tellp();
            bool corr_seekable = false;
            if (corr_os->good() && cp0 >= 0) {
                corr_os->seekp(cp0);
                if (corr_os->good()) {
                    corr_seekable = true;
                    corr_base_offset = static_cast<size_t>(cp0);
                }
            }
            if (!corr_seekable) {
                throw std::runtime_error("Hybrid correction stream (.takc) must be seekable");
            }
        }

        os.write("tBaK", 4);
        size_t si_md_offset = 0;
        if (os_seekable) {
            std::streampos const si_pos = os.tellp();
            if (!os || si_pos < 0) throw std::runtime_error("Failed to write TAK header");
            si_md_offset = static_cast<size_t>(si_pos);
        } else if (!os) {
            throw std::runtime_error("Failed to write TAK header");
        }

        uint32_t channel_mask = 0;
        if (wav.fmt_chunk.size() >= 40 && wav.fmt_chunk[0] == 0xFE && wav.fmt_chunk[1] == 0xFF) {
            // Extensible format (explicit unsigned little-endian unpack).
            channel_mask = static_cast<uint32_t>(wav.fmt_chunk[20]) | (static_cast<uint32_t>(wav.fmt_chunk[21]) << 8) |
                           (static_cast<uint32_t>(wav.fmt_chunk[22]) << 16) |
                           (static_cast<uint32_t>(wav.fmt_chunk[23]) << 24);
        }

        // Capture by value so background worker threads never touch stack references.
        auto write_format_info = [channels, bps, channel_mask](BitStreamWriter &fw) {
            if (channels > 2) {
                fw.write_bits(1, 1); // has_extended_format = 1
                fw.write_bits(static_cast<uint32_t>(bps - 1), takdecomp::constants::FORMAT_VALID_BITS);
                if (channel_mask != 0u) {
                    fw.write_bits(1, 1); // has_channel_layout = 1

                    constexpr uint32_t tak_channel_layouts[19] = {
                        0,     0x1,   0x2,   0x4,    0x8,    0x10,   0x20,   0x40,    0x80,   0x100,
                        0x200, 0x400, 0x800, 0x1000, 0x2000, 0x4000, 0x8000, 0x10000, 0x20000};

                    // Never write more than `channels` entries even if channel_mask
                    // has extra bits set, otherwise StreamInfo desynchronizes.
                    int written_channels = 0;
                    for (int i = 1; i < 19 && written_channels < channels; i++) {
                        if ((channel_mask & tak_channel_layouts[i]) != 0u) {
                            fw.write_bits(static_cast<uint32_t>(i), takdecomp::constants::FORMAT_CH_LAYOUT_BITS);
                            written_channels++;
                        }
                    }
                    // If channel_mask has fewer bits than channels, pad with 0s.
                    while (written_channels < channels) {
                        fw.write_bits(0, takdecomp::constants::FORMAT_CH_LAYOUT_BITS);
                        written_channels++;
                    }
                } else {
                    fw.write_bits(0, 1); // has_channel_layout = 0
                }
            } else {
                fw.write_bits(0, 1); // has_extended_format = 0
            }
        };

        int frame_samples = 0;
        int frame_size_type = 0;
        select_frame_size(sample_rate, bps, cfg, frame_samples, frame_size_type);

        int const recorded_profile = std::clamp(cfg.preset, 0, 5);

        auto write_si = [&](int64_t ts, int frame_size_type_val, int profile_val) {
            BitStreamWriter si_gb;
            takdecomp::CodecType const codec =
                (channels > 2) ? takdecomp::CodecType::MultiChannel : takdecomp::CodecType::MonoStereo;
            si_gb.write_bits(static_cast<uint32_t>(codec), takdecomp::constants::ENCODER_CODEC_BITS);
            si_gb.write_bits(static_cast<uint32_t>(profile_val), takdecomp::constants::ENCODER_PROFILE_BITS);

            si_gb.write_bits(static_cast<uint32_t>(frame_size_type_val),
                             takdecomp::constants::SIZE_FRAME_DURATION_BITS);
            si_gb.write_bits64(static_cast<uint64_t>(ts), takdecomp::constants::SIZE_SAMPLES_NUM_BITS);
            si_gb.write_bits(0, takdecomp::constants::FORMAT_DATA_TYPE_BITS);
            si_gb.write_bits(static_cast<uint32_t>(sample_rate - takdecomp::constants::SAMPLE_RATE_MIN),
                             takdecomp::constants::FORMAT_SAMPLE_RATE_BITS);
            si_gb.write_bits(static_cast<uint32_t>(bps - takdecomp::constants::BPS_MIN),
                             takdecomp::constants::FORMAT_BPS_BITS);
            si_gb.write_bits(static_cast<uint32_t>(channels - takdecomp::constants::CHANNELS_MIN),
                             takdecomp::constants::FORMAT_CHANNEL_BITS);
            write_format_info(si_gb);
            si_gb.align_write_bits();
            return si_gb;
        };

        BitStreamWriter si_gb = write_si(total_samples, frame_size_type, recorded_profile);
        std::vector<uint8_t> si_payload = si_gb.get_data();
        uint32_t const si_crc = takdecomp::compute_crc24(si_payload.data(), si_payload.size());
        si_payload.push_back(static_cast<uint8_t>((si_crc >> 16) & 0xFFu));
        si_payload.push_back(static_cast<uint8_t>((si_crc >> 8) & 0xFFu));
        si_payload.push_back(static_cast<uint8_t>(si_crc & 0xFFu));
        write_metadata_block(os, 0x01, si_payload.data(), si_payload.size());

        size_t last_frame_md_offset = 0;
        if (os_seekable) {
            std::streampos const lf_pos = os.tellp();
            if (!os || lf_pos < 0) throw std::runtime_error("Failed to write TAK metadata");
            last_frame_md_offset = static_cast<size_t>(lf_pos) + 4; // Skip type (1 byte) and size (3 bytes)
            uint8_t const lf_placeholder[11] = {0};
            write_metadata_block(os, 0x07, lf_placeholder, 11);
        }

        // [patch][minor][major][eval<<4 | preset]: matches the reference Takc.exe layout.
        uint8_t const enc_preset_byte =
            static_cast<uint8_t>(((std::clamp(cfg.eval_level, 0, 2) & 0x0F) << 4) | (recorded_profile & 0x0F));
        uint8_t enc_info[7] = {0x03, 0x03, 0x02, enc_preset_byte, 0, 0, 0};
        uint32_t const enc_crc = takdecomp::compute_crc24(enc_info, 4);
        enc_info[4] = static_cast<uint8_t>((enc_crc >> 16) & 0xFFu);
        enc_info[5] = static_cast<uint8_t>((enc_crc >> 8) & 0xFFu);
        enc_info[6] = static_cast<uint8_t>(enc_crc & 0xFFu);
        write_metadata_block(os, 0x04, enc_info, 7);

        // Skip SimpleWaveData for float inputs because TAK stores 24-bit integer PCM
        // (restoring a float WAVE header over 24-bit int PCM would corrupt the WAV).
        bool wrote_simple_wave_data = false;
        uint64_t unstored_tail = 0;
        if (cfg.wave_metadata_mode != 0 && !wav.is_float) {
            // "Simple wave data": the source file's bytes before and after the
            // PCM payload ([head:24][tail:24][head][tail][crc]), so a decoder can
            // reproduce the original WAV byte for byte.
            const std::vector<uint8_t> &head = wav.header_data;
            std::vector<uint8_t> tail;
            bool is_seekable = false;

            if (!unknown_len && &is != &std::cin) {
                std::streampos const after_header = is.tellg();
                if (after_header >= 0) {
                    is_seekable = true;
                    int64_t const data_bytes = total_samples * src_block_align;
                    is.seekg(0, std::ios::end);
                    std::streampos const end_pos = is.tellg();
                    if (end_pos >= after_header) {
                        int64_t const tail_size = static_cast<int64_t>(end_pos - after_header) - data_bytes;
                        if (tail_size > 0) unstored_tail = static_cast<uint64_t>(tail_size);
                        if (tail_size > 0 && static_cast<uint64_t>(tail_size) <= 0xFFFFF0u) {
                            is.seekg(after_header + static_cast<std::streamoff>(data_bytes), std::ios::beg);
                            tail.resize(static_cast<size_t>(tail_size));
                            is.read(reinterpret_cast<char *>(tail.data()), static_cast<std::streamsize>(tail_size));
                        }
                    }
                    is.clear();
                    is.seekg(after_header, std::ios::beg);
                } else {
                    is.clear();
                }
            }

            size_t const max_wm_bytes = max_wave_metadata(cfg);

            // -ihs or a non-seekable pipe cannot read trailing WAV chunks, so do not
            // embed the source RIFF header (whose riffSize might include unread tail chunks);
            // the decoder synthesises an exact header from StreamInfo instead.
            if (!unknown_len && is_seekable && head.size() + tail.size() <= max_wm_bytes &&
                6 + head.size() + tail.size() <= 0xFFFFF0u) {
                std::vector<uint8_t> swd(6 + head.size() + tail.size());
                auto put24 = [&swd](size_t off, size_t v) {
                    swd[off] = static_cast<uint8_t>(v & 0xFFu);
                    swd[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
                    swd[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
                };
                put24(0, head.size());
                put24(3, tail.size());
                std::memcpy(swd.data() + 6, head.data(), head.size());
                if (!tail.empty()) {
                    std::memcpy(swd.data() + 6 + head.size(), tail.data(), tail.size());
                }

                uint32_t const swd_crc = takdecomp::compute_crc24(swd.data(), swd.size());
                swd.push_back(static_cast<uint8_t>((swd_crc >> 16) & 0xFFu));
                swd.push_back(static_cast<uint8_t>((swd_crc >> 8) & 0xFFu));
                swd.push_back(static_cast<uint8_t>(swd_crc & 0xFFu));
                write_metadata_block(os, 0x03, swd.data(), swd.size());
                wrote_simple_wave_data = true;
                unstored_tail -= tail.size();
            }
        }

        bool const exact_file_guaranteed = (!use_lossy || write_corr) && wrote_simple_wave_data && unstored_tail == 0u;
        if (cfg.require_exact_file && !exact_file_guaranteed) {
            throw std::runtime_error(kNotExactFile);
        }

        // Optional CRC-24-protected SeekTable (0x02) placeholder when total_samples is known up front.
        size_t seek_table_md_offset = 0;
        uint16_t seek_interval = 0;
        size_t seek_expected_entries = 0;
        std::vector<takdecomp::SeekIndex::Entry> seek_entries;
        if (cfg.write_seek_table && os_seekable && !unknown_len && total_samples > 0 && frame_samples > 0) {
            seek_interval = static_cast<uint16_t>(std::clamp(cfg.seek_interval_frames, 1, 65535));
            uint64_t const exp_frames =
                (static_cast<uint64_t>(total_samples) + static_cast<uint64_t>(frame_samples) - 1u) /
                static_cast<uint64_t>(frame_samples);
            size_t const exp_entries = static_cast<size_t>((exp_frames + seek_interval - 1u) / seek_interval);
            size_t const st_bytes = 15u + exp_entries * 12u;
            if (exp_entries > 0 && st_bytes <= 0xFFFFF0u) {
                std::streampos const sp = os.tellp();
                if (!os || sp < 0) throw std::runtime_error("Failed to write SeekTable placeholder");
                seek_table_md_offset = static_cast<size_t>(sp);
                seek_expected_entries = exp_entries;
                seek_entries.reserve(exp_entries);
                std::vector<uint8_t> st_placeholder(st_bytes, 0);
                write_metadata_block(os, static_cast<uint8_t>(takdecomp::MetaDataType::SeekTable),
                                     st_placeholder.data(), st_placeholder.size());
            }
        }

        // 0x06 in TAK is MD5, which causes ffmpeg to fail if size != 19.
        // Auto-enable MD5 on seekable main .tak when writing a hybrid .takc sidecar.
        bool const write_main_md5 = (cfg.write_md5 || write_corr) && os_seekable;
        bool const need_md5 = write_main_md5 || (use_lossy && cfg.verify) || write_corr;

        size_t md5_md_offset = 0;
        if (write_main_md5) {
            std::streampos const mp = os.tellp();
            if (!os || mp < 0) throw std::runtime_error("Failed to write MD5 metadata placeholder");
            md5_md_offset = static_cast<size_t>(mp);
            uint8_t md5_placeholder[23] = {0};
            md5_placeholder[0] = 0x06; // Type MD5
            md5_placeholder[1] = 19;   // Size LE (16 + 3)
            os.write(reinterpret_cast<const char *>(md5_placeholder), 23);
        }

        os.write("\x00\x00\x00\x00", 4);

        size_t audio_start_offset = 0;
        if (os_seekable) {
            std::streampos const audio_start_pos = os.tellp();
            if (!os || audio_start_pos < 0) throw std::runtime_error("Failed to write TAK metadata end marker");
            audio_start_offset = static_cast<size_t>(audio_start_pos);
        } else if (!os) {
            throw std::runtime_error("Failed to write TAK metadata end marker");
        }
        size_t last_frame_start = 0;
        size_t last_frame_size = 0;

        // Hybrid .takc correction stream header & embedded TAK 2.3.3 metadata.
        size_t corr_si_md_offset = 0;
        size_t corr_lf_md_offset = 0;
        size_t corr_md5_md_offset = 0;
        size_t corr_audio_start_offset = 0;
        size_t corr_last_frame_start = 0;
        size_t corr_last_frame_size = 0;
        EncoderConfig corr_cfg;
        if (write_corr) {
            corr_cfg.preset = 0;
            corr_cfg.eval_level = 0;
            corr_cfg.max_filter_order_idx = 3; // up to 16 taps (fast & optimal for noise-shaped residuals)
            corr_cfg.max_frame_lpc_mode = 1;
            corr_cfg.exact_frame_candidates = 1;
            corr_cfg.try_burg = false;
            corr_cfg.try_tukey = false;
            corr_cfg.try_size7 = false;
            corr_cfg.fast_split_screen = true;
            corr_cfg.deep_polish = false;
            corr_cfg.refinement_passes = 0;
            corr_cfg.refinement_taps = 0;
            corr_cfg.test_filters = true;
            corr_cfg.test_subframe_splits = true;
            corr_cfg.try_mc_decorr = true;
            corr_cfg.lossy_quality = -1;
            corr_cfg.write_md5 = true;
            corr_cfg.wave_metadata_mode = 0;
            corr_cfg.frame_size_limit = frame_samples;
            corr_cfg.threads = cfg.threads;

            uint8_t const takc_placeholder[43] = {0};
            corr_os->write(reinterpret_cast<const char *>(takc_placeholder), 43);
            corr_os->write("tBaK", 4);
            std::streampos const csi_pos = corr_os->tellp();
            if (!*corr_os || csi_pos < 0) throw std::runtime_error("Failed to write TAKC header");
            corr_si_md_offset = static_cast<size_t>(csi_pos);

            BitStreamWriter csi_gb = write_si(total_samples, frame_size_type, 0);
            std::vector<uint8_t> csi_payload = csi_gb.get_data();
            uint32_t const csi_crc = takdecomp::compute_crc24(csi_payload.data(), csi_payload.size());
            csi_payload.push_back(static_cast<uint8_t>((csi_crc >> 16) & 0xFFu));
            csi_payload.push_back(static_cast<uint8_t>((csi_crc >> 8) & 0xFFu));
            csi_payload.push_back(static_cast<uint8_t>(csi_crc & 0xFFu));
            write_metadata_block(*corr_os, 0x01, csi_payload.data(), csi_payload.size());

            std::streampos const clf_pos = corr_os->tellp();
            if (!*corr_os || clf_pos < 0) throw std::runtime_error("Failed to write TAKC metadata");
            corr_lf_md_offset = static_cast<size_t>(clf_pos) + 4;
            uint8_t const clf_placeholder[11] = {0};
            write_metadata_block(*corr_os, 0x07, clf_placeholder, 11);

            uint8_t cenc_info[7] = {0x03, 0x03, 0x02, 0x00, 0, 0, 0};
            uint32_t const cenc_crc = takdecomp::compute_crc24(cenc_info, 4);
            cenc_info[4] = static_cast<uint8_t>((cenc_crc >> 16) & 0xFFu);
            cenc_info[5] = static_cast<uint8_t>((cenc_crc >> 8) & 0xFFu);
            cenc_info[6] = static_cast<uint8_t>(cenc_crc & 0xFFu);
            write_metadata_block(*corr_os, 0x04, cenc_info, 7);

            std::streampos const cmp = corr_os->tellp();
            if (!*corr_os || cmp < 0) throw std::runtime_error("Failed to write TAKC MD5 placeholder");
            corr_md5_md_offset = static_cast<size_t>(cmp);
            uint8_t cmd5_placeholder[23] = {0};
            cmd5_placeholder[0] = 0x06;
            cmd5_placeholder[1] = 19;
            corr_os->write(reinterpret_cast<const char *>(cmd5_placeholder), 23);

            corr_os->write("\x00\x00\x00\x00", 4);
            std::streampos const ca_pos = corr_os->tellp();
            if (!*corr_os || ca_pos < 0) throw std::runtime_error("Failed to write TAKC metadata end");
            corr_audio_start_offset = static_cast<size_t>(ca_pos);
        }

        int64_t remaining_samples = total_samples;
        int frame_num = 0;
        MD5 md5;
        MD5 orig_md5;
        MD5 err_md5;

        struct FrameRes {
            std::vector<uint8_t> data;
            bool is_last = false;
        };
        struct FramePairRes {
            FrameRes main;
            FrameRes corr;
            bool has_corr = false;
        };

        uint64_t const header_total_samples = unknown_len ? 0ULL : static_cast<uint64_t>(total_samples);

        std::unique_ptr<PsychoacousticProcessor> psycho;
        if (use_lossy) {
            psycho = std::make_unique<PsychoacousticProcessor>(sample_rate, channels, bps, cfg.lossy_quality);
        }

        // Embed periodic StreamInfo every ~2 seconds when SeekTable/random access is enabled
        // (matching Reference Takc.exe's mid-stream sync behavior).
        int const info_interval_frames =
            (cfg.write_seek_table && frame_samples > 0) ? std::max(1, (2 * sample_rate) / frame_samples) : 0;

        FrameEncoder const main_frame_enc(sample_rate, channels, bps, cfg, header_total_samples, channel_mask);
        std::unique_ptr<FrameEncoder> corr_frame_enc;
        if (write_corr) {
            corr_frame_enc = std::make_unique<FrameEncoder>(sample_rate, channels, bps, corr_cfg, header_total_samples,
                                                            channel_mask);
        }

        auto encode_frame_pair = [&main_frame_enc, &corr_frame_enc, info_interval_frames](
                                     const std::vector<std::vector<int32_t>> &main_c,
                                     const std::vector<std::vector<int32_t>> &corr_c, bool has_corr,
                                     int current_frame_samples, int f_num, bool is_last) -> FramePairRes {
            bool const embed = (f_num == 0) || (info_interval_frames > 0 && (f_num % info_interval_frames) == 0);
            FramePairRes out;
            out.main = {main_frame_enc.encode_planar_frame(main_c, current_frame_samples, static_cast<uint32_t>(f_num),
                                                           is_last, embed),
                        is_last};
            if (has_corr && corr_frame_enc != nullptr) {
                out.corr = {corr_frame_enc->encode_planar_frame(corr_c, current_frame_samples,
                                                                static_cast<uint32_t>(f_num), is_last, f_num == 0),
                            is_last};
                out.has_corr = true;
            }
            return out;
        };

        auto process_frame_raw = [channels, bps, &main_frame_enc, info_interval_frames](
                                     const std::vector<uint8_t> &raw_bytes, int current_frame_samples, int f_num,
                                     bool is_last) -> FramePairRes {
            bool const embed = (f_num == 0) || (info_interval_frames > 0 && (f_num % info_interval_frames) == 0);
            auto c = unpack_pcm_frame(raw_bytes, current_frame_samples, channels, bps, false);
            FramePairRes out;
            out.main = {main_frame_enc.encode_planar_frame(c, current_frame_samples, static_cast<uint32_t>(f_num),
                                                           is_last, embed),
                        is_last};
            out.has_corr = false;
            return out;
        };

        int const hw_threads = static_cast<int>(std::thread::hardware_concurrency());
        int const eff_threads =
            (cfg.threads <= 0) ? std::clamp(hw_threads > 0 ? hw_threads : 1, 1, 8) : std::min(cfg.threads, 64);
        size_t const max_in_flight = static_cast<size_t>(std::max(1, eff_threads));
        // Persistent bounded-queue worker pool (created lazily only on multi-frame streams).
        std::unique_ptr<WorkerPool> pool;
        auto get_pool = [&]() -> WorkerPool & {
            if (!pool) {
                pool = std::make_unique<WorkerPool>(static_cast<size_t>(eff_threads), max_in_flight * 2u);
            }
            return *pool;
        };
        std::deque<std::future<FramePairRes>> futures;
        int64_t real_total_samples = 0;
        bool wrote_last_frame = false;
        uint32_t written_frame_num = 0;

        auto write_frame_result = [&](const FramePairRes &res) {
            if (os_seekable) {
                bool const need_pos = res.main.is_last || (seek_table_md_offset > 0 && seek_interval > 0 &&
                                                           (written_frame_num % seek_interval) == 0 &&
                                                           seek_entries.size() < seek_expected_entries);
                if (need_pos) {
                    std::streampos const lp = os.tellp();
                    if (!os || lp < 0) throw std::runtime_error("Failed to query TAK output stream position");
                    size_t const fpos = static_cast<size_t>(lp);
                    if (seek_table_md_offset > 0 && seek_interval > 0 && (written_frame_num % seek_interval) == 0 &&
                        seek_entries.size() < seek_expected_entries) {
                        seek_entries.push_back({written_frame_num, static_cast<uint64_t>(fpos - audio_start_offset)});
                    }
                    if (res.main.is_last) {
                        last_frame_start = fpos;
                        last_frame_size = res.main.data.size();
                    }
                }
            }
            if (res.main.is_last) wrote_last_frame = true;
            os.write(reinterpret_cast<const char *>(res.main.data.data()),
                     static_cast<std::streamsize>(res.main.data.size()));
            if (!os) throw std::runtime_error("Failed to write TAK frame");

            if (res.has_corr && corr_os != nullptr) {
                if (res.corr.is_last) {
                    std::streampos const clp = corr_os->tellp();
                    if (!*corr_os || clp < 0) throw std::runtime_error("Failed to query TAKC output stream position");
                    corr_last_frame_start = static_cast<size_t>(clp);
                    corr_last_frame_size = res.corr.data.size();
                }
                corr_os->write(reinterpret_cast<const char *>(res.corr.data.data()),
                               static_cast<std::streamsize>(res.corr.data.size()));
                if (!*corr_os) throw std::runtime_error("Failed to write TAKC correction frame");
            }
            written_frame_num++;
        };

        // Helper: read one frame of raw PCM bytes from the WAV stream.
        struct ReadFrame {
            std::vector<uint8_t> raw_bytes;
            std::vector<std::vector<int32_t>> samples;
            int n_samples = 0;
            bool is_last = false;
        };
        auto read_next_frame = [&](ReadFrame &out) -> bool {
            if (!unknown_len && remaining_samples <= 0) return false;

            int current_frame_samples =
                unknown_len ? frame_samples
                            : static_cast<int>(std::min(static_cast<int64_t>(frame_samples), remaining_samples));

            std::vector<uint8_t> raw_bytes(static_cast<size_t>(current_frame_samples) *
                                           static_cast<size_t>(src_block_align));
            is.read(reinterpret_cast<char *>(raw_bytes.data()), static_cast<std::streamsize>(raw_bytes.size()));
            std::streamsize const bytes_read = is.gcount();
            if (bytes_read <= 0) return false;

            if (static_cast<size_t>(bytes_read) < raw_bytes.size()) {
                // A trailing partial sample cannot be encoded, and truncating it
                // silently would write a short frame without a last-frame mark.
                if (bytes_read % src_block_align != 0) {
                    throw std::runtime_error("Input ends with an incomplete audio sample");
                }
                raw_bytes.resize(static_cast<size_t>(bytes_read));
                current_frame_samples = static_cast<int>(bytes_read / src_block_align);
            }

            real_total_samples += current_frame_samples;
            if (real_total_samples > kMaxTotalSamples) {
                throw std::runtime_error("Input exceeds TAK 35-bit sample count limit");
            }
            if (!unknown_len) remaining_samples -= current_frame_samples;

            // With -ihs / unknown-length pipe nothing follows a full final frame,
            // so end-of-input is what marks it as the last one.
            bool is_last = false;
            if (unknown_len) {
                is_last = (bytes_read < static_cast<std::streamsize>(frame_samples) * src_block_align) ||
                          (is.peek() == std::char_traits<char>::eof());
            } else {
                is_last = remaining_samples <= 0;
            }

            out.raw_bytes = std::move(raw_bytes);
            out.n_samples = current_frame_samples;
            out.is_last = is_last;
            return true;
        };

        if (!use_lossy) {
            while (true) {
                if (frame_num > kMaxFrameNum) {
                    throw std::runtime_error("Input exceeds TAK 21-bit frame count limit");
                }
                ReadFrame rf;
                if (!read_next_frame(rf)) break;

                if (need_md5) md5.update(rf.raw_bytes.data(), rf.raw_bytes.size());

                if (eff_threads > 1 && (!rf.is_last || !futures.empty())) {
                    futures.push_back(get_pool().submit(process_frame_raw, std::move(rf.raw_bytes), rf.n_samples,
                                                        frame_num, rf.is_last));

                    while (futures.size() >= max_in_flight) {
                        FramePairRes const res = futures.front().get();
                        futures.pop_front();
                        write_frame_result(res);
                    }
                } else {
                    FramePairRes const res = process_frame_raw(rf.raw_bytes, rf.n_samples, frame_num, rf.is_last);
                    write_frame_result(res);
                }

                if (progress) {
                    progress(real_total_samples, unknown_len ? real_total_samples : total_samples);
                }

                frame_num++;
                if (rf.is_last) break;
            }
        } else {
            // Optional psychoacoustic lossy pipeline with exact 1-frame lookahead for
            // seamless cross-frame WOLA continuity, deterministic single/multi-thread
            // output, optional hybrid .takc residual generation, and MD5 over exact PCM.
            ReadFrame cur_rf;
            bool has_cur = read_next_frame(cur_rf);
            if (has_cur) {
                cur_rf.samples = unpack_pcm_frame(cur_rf.raw_bytes, cur_rf.n_samples, channels, bps, wav.is_float);
                cur_rf.raw_bytes.clear();
            }

            std::vector<uint8_t> packed_md5_buf;
            std::vector<uint8_t> packed_orig_buf;
            std::vector<uint8_t> packed_err_buf;
            int64_t processed_samples = 0;

            while (has_cur) {
                if (frame_num > kMaxFrameNum) {
                    throw std::runtime_error("Input exceeds TAK 21-bit frame count limit");
                }

                ReadFrame next_rf;
                bool has_next = false;
                if (!cur_rf.is_last) {
                    has_next = read_next_frame(next_rf);
                    if (has_next) {
                        next_rf.samples =
                            unpack_pcm_frame(next_rf.raw_bytes, next_rf.n_samples, channels, bps, wav.is_float);
                        next_rf.raw_bytes.clear();
                    } else {
                        cur_rf.is_last = true;
                    }
                }

                std::vector<std::vector<int32_t>> orig_samples;
                if (write_corr) {
                    orig_samples = cur_rf.samples;
                    pack_pcm_frame(orig_samples, cur_rf.n_samples, channels, bps, packed_orig_buf);
                    orig_md5.update(packed_orig_buf.data(), packed_orig_buf.size());
                }

                psycho->process_frame(cur_rf.samples, has_next ? &next_rf.samples : nullptr,
                                      has_next ? next_rf.n_samples : 0);

                if (need_md5) {
                    pack_pcm_frame(cur_rf.samples, cur_rf.n_samples, channels, bps, packed_md5_buf);
                    md5.update(packed_md5_buf.data(), packed_md5_buf.size());
                }

                std::vector<std::vector<int32_t>> err_samples;
                if (write_corr) {
                    err_samples.assign(static_cast<size_t>(channels),
                                       std::vector<int32_t>(static_cast<size_t>(cur_rf.n_samples)));
                    for (int ch = 0; ch < channels; ch++) {
                        const int32_t *o = orig_samples[static_cast<size_t>(ch)].data();
                        const int32_t *l = cur_rf.samples[static_cast<size_t>(ch)].data();
                        int32_t *e = err_samples[static_cast<size_t>(ch)].data();
                        for (int i = 0; i < cur_rf.n_samples; i++) {
                            e[i] = wrap_bps_diff(o[i], l[i], bps);
                        }
                    }
                    pack_pcm_frame(err_samples, cur_rf.n_samples, channels, bps, packed_err_buf);
                    err_md5.update(packed_err_buf.data(), packed_err_buf.size());
                }

                processed_samples += cur_rf.n_samples;
                bool const was_last = cur_rf.is_last;

                if (eff_threads > 1 && (!was_last || !futures.empty())) {
                    futures.push_back(get_pool().submit(encode_frame_pair, std::move(cur_rf.samples),
                                                        std::move(err_samples), write_corr, cur_rf.n_samples, frame_num,
                                                        was_last));

                    while (futures.size() >= max_in_flight) {
                        FramePairRes const res = futures.front().get();
                        futures.pop_front();
                        write_frame_result(res);
                    }
                } else {
                    FramePairRes const res = encode_frame_pair(cur_rf.samples, err_samples, write_corr,
                                                               cur_rf.n_samples, frame_num, was_last);
                    write_frame_result(res);
                }

                if (progress) {
                    progress(processed_samples, unknown_len ? real_total_samples : total_samples);
                }

                frame_num++;
                if (was_last) break;
                cur_rf = std::move(next_rf);
                has_cur = has_next;
            }
        }

        // Flush remaining futures
        while (!futures.empty()) {
            FramePairRes const res = futures.front().get();
            futures.pop_front();
            write_frame_result(res);
        }

        // A stream must end with a frame marked as the last one; if input ran
        // out first there is no valid last-frame offset to record.
        if (!wrote_last_frame || (os_seekable && last_frame_start < audio_start_offset)) {
            throw std::runtime_error("Input ended before a final frame could be encoded");
        }

        if (os_seekable) {
            uint64_t const last_frame_rel = static_cast<uint64_t>(last_frame_start - audio_start_offset);
            if (last_frame_rel > kMaxLastFramePos || last_frame_size > kMaxLastFrameSize) {
                throw std::runtime_error("Last frame metadata exceeds TAK format limits");
            }

            // Patch LastFrame metadata
            if (last_frame_md_offset > 0) {
                os.seekp(static_cast<std::streamoff>(last_frame_md_offset));
                uint8_t lf_data[11];
                lf_data[0] = static_cast<uint8_t>(last_frame_rel & 0xFFu);
                lf_data[1] = static_cast<uint8_t>((last_frame_rel >> 8) & 0xFFu);
                lf_data[2] = static_cast<uint8_t>((last_frame_rel >> 16) & 0xFFu);
                lf_data[3] = static_cast<uint8_t>((last_frame_rel >> 24) & 0xFFu);
                lf_data[4] = static_cast<uint8_t>((last_frame_rel >> 32) & 0xFFu);
                lf_data[5] = static_cast<uint8_t>(last_frame_size & 0xFFu);
                lf_data[6] = static_cast<uint8_t>((last_frame_size >> 8) & 0xFFu);
                lf_data[7] = static_cast<uint8_t>((last_frame_size >> 16) & 0xFFu);

                uint32_t const lf_crc = takdecomp::compute_crc24(lf_data, 8);
                lf_data[8] = static_cast<uint8_t>((lf_crc >> 16) & 0xFFu);
                lf_data[9] = static_cast<uint8_t>((lf_crc >> 8) & 0xFFu);
                lf_data[10] = static_cast<uint8_t>(lf_crc & 0xFFu);
                os.write(reinterpret_cast<const char *>(lf_data), 11);
            }

            // Patch StreamInfo if we didn't know total_samples
            if (unknown_len) {
                os.seekp(static_cast<std::streamoff>(si_md_offset + 4));
                BitStreamWriter new_si_gb = write_si(real_total_samples, frame_size_type, recorded_profile);
                std::vector<uint8_t> new_si_payload = new_si_gb.get_data();
                uint32_t const new_si_crc = takdecomp::compute_crc24(new_si_payload.data(), new_si_payload.size());
                new_si_payload.push_back(static_cast<uint8_t>((new_si_crc >> 16) & 0xFFu));
                new_si_payload.push_back(static_cast<uint8_t>((new_si_crc >> 8) & 0xFFu));
                new_si_payload.push_back(static_cast<uint8_t>(new_si_crc & 0xFFu));
                os.write(reinterpret_cast<const char *>(new_si_payload.data()),
                         static_cast<std::streamsize>(new_si_payload.size()));
            }

            // Patch SeekTable (0x02) if reserved.
            if (seek_table_md_offset > 0 && seek_entries.size() == seek_expected_entries) {
                std::vector<uint8_t> const st_payload = takdecomp::SeekIndex::serialize(seek_entries, seek_interval);
                os.seekp(static_cast<std::streamoff>(seek_table_md_offset + 4));
                os.write(reinterpret_cast<const char *>(st_payload.data()),
                         static_cast<std::streamsize>(st_payload.size()));
            }

            os.seekp(0, std::ios::end);
        }

        if (progress) {
            progress(real_total_samples, real_total_samples);
        }

        if (need_md5) {
            md5.finalize();
            if (write_main_md5 && md5_md_offset > 0) {
                os.seekp(static_cast<std::streamoff>(md5_md_offset + 4));
                auto const digest = md5.digest();
                os.write(reinterpret_cast<const char *>(digest.data()), 16);
                uint32_t const md5_crc = takdecomp::compute_crc24(digest.data(), 16);
                uint8_t const crc_be[3] = {static_cast<uint8_t>((md5_crc >> 16) & 0xffu),
                                           static_cast<uint8_t>((md5_crc >> 8) & 0xffu),
                                           static_cast<uint8_t>(md5_crc & 0xffu)};
                os.write(reinterpret_cast<const char *>(crc_be), 3);
                os.seekp(0, std::ios::end);
            }
        }

        if (cfg.write_ape_tag && !cfg.ape_tags.empty()) {
            ApeTagWriter ape;
            for (const auto &pair : cfg.ape_tags) ape.add_item(pair.first, pair.second);
            std::vector<uint8_t> const ape_data = ape.generate();
            if (!ape_data.empty()) {
                os.write(reinterpret_cast<const char *>(ape_data.data()),
                         static_cast<std::streamsize>(ape_data.size()));
            }
        }

        os.flush();
        if (!os) {
            throw std::runtime_error("Failed to write TAK output");
        }

        if (write_corr) {
            if (corr_last_frame_start < corr_audio_start_offset) {
                throw std::runtime_error("TAKC correction stream ended before a final frame");
            }
            uint64_t const corr_lf_rel = static_cast<uint64_t>(corr_last_frame_start - corr_audio_start_offset);
            if (corr_lf_rel > kMaxLastFramePos || corr_last_frame_size > kMaxLastFrameSize) {
                throw std::runtime_error("TAKC last frame metadata exceeds TAK format limits");
            }

            corr_os->seekp(static_cast<std::streamoff>(corr_lf_md_offset));
            uint8_t clf_data[11];
            clf_data[0] = static_cast<uint8_t>(corr_lf_rel & 0xFFu);
            clf_data[1] = static_cast<uint8_t>((corr_lf_rel >> 8) & 0xFFu);
            clf_data[2] = static_cast<uint8_t>((corr_lf_rel >> 16) & 0xFFu);
            clf_data[3] = static_cast<uint8_t>((corr_lf_rel >> 24) & 0xFFu);
            clf_data[4] = static_cast<uint8_t>((corr_lf_rel >> 32) & 0xFFu);
            clf_data[5] = static_cast<uint8_t>(corr_last_frame_size & 0xFFu);
            clf_data[6] = static_cast<uint8_t>((corr_last_frame_size >> 8) & 0xFFu);
            clf_data[7] = static_cast<uint8_t>((corr_last_frame_size >> 16) & 0xFFu);
            uint32_t const clf_crc = takdecomp::compute_crc24(clf_data, 8);
            clf_data[8] = static_cast<uint8_t>((clf_crc >> 16) & 0xFFu);
            clf_data[9] = static_cast<uint8_t>((clf_crc >> 8) & 0xFFu);
            clf_data[10] = static_cast<uint8_t>(clf_crc & 0xFFu);
            corr_os->write(reinterpret_cast<const char *>(clf_data), 11);

            if (unknown_len) {
                corr_os->seekp(static_cast<std::streamoff>(corr_si_md_offset + 4));
                BitStreamWriter new_csi_gb = write_si(real_total_samples, frame_size_type, 0);
                std::vector<uint8_t> new_csi_payload = new_csi_gb.get_data();
                uint32_t const new_csi_crc = takdecomp::compute_crc24(new_csi_payload.data(), new_csi_payload.size());
                new_csi_payload.push_back(static_cast<uint8_t>((new_csi_crc >> 16) & 0xFFu));
                new_csi_payload.push_back(static_cast<uint8_t>((new_csi_crc >> 8) & 0xFFu));
                new_csi_payload.push_back(static_cast<uint8_t>(new_csi_crc & 0xFFu));
                corr_os->write(reinterpret_cast<const char *>(new_csi_payload.data()),
                               static_cast<std::streamsize>(new_csi_payload.size()));
            }

            orig_md5.finalize();
            err_md5.finalize();
            auto const err_digest = err_md5.digest();
            corr_os->seekp(static_cast<std::streamoff>(corr_md5_md_offset + 4));
            corr_os->write(reinterpret_cast<const char *>(err_digest.data()), 16);
            uint32_t const emd5_crc = takdecomp::compute_crc24(err_digest.data(), 16);
            uint8_t const ecrc_be[3] = {static_cast<uint8_t>((emd5_crc >> 16) & 0xffu),
                                        static_cast<uint8_t>((emd5_crc >> 8) & 0xffu),
                                        static_cast<uint8_t>(emd5_crc & 0xffu)};
            corr_os->write(reinterpret_cast<const char *>(ecrc_be), 3);

            // Patch 43-byte TAKC wrapper header at corr_base_offset.
            uint8_t takc_hdr[43] = {};
            takc_hdr[0] = 'T';
            takc_hdr[1] = 'A';
            takc_hdr[2] = 'K';
            takc_hdr[3] = 'C';
            takc_hdr[4] = 1;    // version 1
            takc_hdr[5] = 0x03; // flags: bit 0 = has_orig_md5, bit 1 = has_lossy_md5
            takc_hdr[6] = static_cast<uint8_t>(bps);
            takc_hdr[7] = static_cast<uint8_t>(channels);
            auto const orig_digest = orig_md5.digest();
            auto const lossy_digest = md5.digest();
            std::memcpy(takc_hdr + 8, orig_digest.data(), 16);
            std::memcpy(takc_hdr + 24, lossy_digest.data(), 16);
            uint32_t const hdr_crc = takdecomp::compute_crc24(takc_hdr, 40);
            takc_hdr[40] = static_cast<uint8_t>((hdr_crc >> 16) & 0xFFu);
            takc_hdr[41] = static_cast<uint8_t>((hdr_crc >> 8) & 0xFFu);
            takc_hdr[42] = static_cast<uint8_t>(hdr_crc & 0xFFu);
            corr_os->seekp(static_cast<std::streamoff>(corr_base_offset));
            corr_os->write(reinterpret_cast<const char *>(takc_hdr), 43);

            corr_os->seekp(0, std::ios::end);
            corr_os->flush();
            if (!*corr_os) {
                throw std::runtime_error("Failed to write TAKC correction output");
            }
        }

        EncodeResult out_res;
        out_res.md5 = need_md5 ? md5.to_string() : "";
        out_res.exact_file_reconstructible = exact_file_guaranteed;
        out_res.unstored_wave_bytes = unstored_tail;
        out_res.total_samples = static_cast<uint64_t>(real_total_samples);
        out_res.total_frames = static_cast<uint64_t>(frame_num);
        if (write_corr) {
            out_res.orig_md5 = orig_md5.to_string();
            out_res.has_correction = true;
        }
        if (use_lossy && psycho) {
            const auto &st = psycho->stats();
            out_res.lossy = true;
            out_res.avg_shift_bits =
                (st.channel_frames > 0u) ? (st.sum_shift_bits / static_cast<double>(st.channel_frames)) : 0.0;
            if (st.sum_error_sq > 0.0 && st.sum_signal_sq > 0.0) {
                out_res.snr_db = 10.0 * std::log10(st.sum_signal_sq / st.sum_error_sq);
            } else {
                out_res.snr_db = 144.0;
            }
        }
        return out_res;
    }

} // namespace takenc
