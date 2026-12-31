// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/cli/takc.cpp
#include "takc_cli.hpp"

using namespace takdecomp;

namespace takc_cli {

    // the source PCM, so a broken encode is reported here instead of by whoever
    // plays the file later.  The two PCM payloads are compared a chunk at a time,
    // so verifying a long recording does not need either file in memory.
    int verify_encoded(const std::string &input_file, const std::string &tak_file, bool ignore_header_size,
                       bool check_stored_md5, bool quiet, bool no_correction, const std::string &explicit_corr_file,
                       std::string *tak_hash_out) {
        std::string const decoded_file = tak_file + ".verify.wav";
        // Declared before the comparison streams so the decoded file is closed
        // before the guard deletes it (Windows refuses to delete an open file).
        PartialOutputFile cleanup;
        cleanup.track(decoded_file);

        StreamHashCapture tak_capture;
        StreamHashCapture *capture_ptr = nullptr;
        if (tak_hash_out != nullptr) {
            std::error_code sz_ec;
            uintmax_t const sz = std::filesystem::file_size(path_from_utf8(tak_file), sz_ec);
            if (!sz_ec) {
                tak_capture.expected_source_size = static_cast<uint64_t>(sz);
                tak_capture.want_source = true;
                tak_capture.direct_output = true;
                capture_ptr = &tak_capture;
            }
        }

        if (do_decode(tak_file, decoded_file, false, check_stored_md5, true, no_correction, explicit_corr_file,
                      !explicit_corr_file.empty(), {}, 0, nullptr, nullptr, capture_ptr) != 0) {
            std::cerr << "Verification failed: the encoded stream does not decode.\n";
            return 1;
        }
        if (tak_hash_out != nullptr && !tak_capture.source_hash.empty()) {
            *tak_hash_out = std::move(tak_capture.source_hash);
        }

        try {
            std::ifstream source(input_file, std::ios::binary);
            std::ifstream decoded(decoded_file, std::ios::binary);
            if (!source || !decoded) throw std::runtime_error("could not reopen the files for comparison");

            takenc::WavInfo const source_info = takenc::read_wav_header(source, ignore_header_size);
            uint64_t source_bytes = source_info.data_size;
            uint64_t const decoded_bytes = takenc::read_wav_header(decoded).data_size;
            if (ignore_header_size) {
                // -ihs distrusts the declared size, so the real end of the file is
                // what the encoder read. Only whole sample frames were encoded, so
                // a trailing partial frame or tag is not part of the comparison.
                std::streampos const start = source.tellg();
                source.seekg(0, std::ios::end);
                uint64_t const raw = static_cast<uint64_t>(source.tellg() - start);
                source.seekg(start);
                uint64_t const block_align =
                    static_cast<uint64_t>(source_info.channels) * static_cast<uint64_t>(source_info.bps / 8);
                source_bytes = (block_align != 0) ? raw - raw % block_align : raw;
            }

            takenc::MD5 source_md5;
            takenc::MD5 decoded_md5;
            std::array<uint8_t, 1 << 16> source_buf{};
            std::array<uint8_t, 1 << 16> decoded_buf{};
            uint64_t source_left = source_bytes;
            uint64_t decoded_left = decoded_bytes;
            uint64_t matched = 0;

            while (source_left > 0 || decoded_left > 0) {
                auto const take_s = static_cast<size_t>(std::min<uint64_t>(source_buf.size(), source_left));
                auto const take_d = static_cast<size_t>(std::min<uint64_t>(decoded_buf.size(), decoded_left));
                source.read(reinterpret_cast<char *>(source_buf.data()), static_cast<std::streamsize>(take_s));
                decoded.read(reinterpret_cast<char *>(decoded_buf.data()), static_cast<std::streamsize>(take_d));
                if (static_cast<size_t>(source.gcount()) != take_s || static_cast<size_t>(decoded.gcount()) != take_d) {
                    throw std::runtime_error("a file ended before its declared PCM payload");
                }
                if (take_s != take_d || std::memcmp(source_buf.data(), decoded_buf.data(), take_s) != 0) {
                    std::cerr << "Verification failed: decoded PCM differs from the source after " << matched
                              << " bytes.\n";
                    return 1;
                }
                source_md5.update(source_buf.data(), take_s);
                decoded_md5.update(decoded_buf.data(), take_d);
                matched += take_s;
                source_left -= take_s;
                decoded_left -= take_d;
            }

            source_md5.finalize();
            decoded_md5.finalize();

            if (std::memcmp(source_md5.digest().data(), decoded_md5.digest().data(), 16) != 0) {
                std::cerr << "Verification failed: PCM MD5 mismatch: decoded " << hex16(decoded_md5.digest())
                          << ", source " << hex16(source_md5.digest()) << ".\n";
                return 1;
            }

            if (!quiet) {
                std::cout << "Verification passed: decoded PCM matches the source (" << matched << " bytes, MD5 "
                          << hex16(decoded_md5.digest()) << ")\n";
            }
            return 0;
        } catch (const std::exception &e) {
            std::cerr << "Verification failed: " << e.what() << ".\n";
            return 1;
        }
    }

    // -v for optional lossy mode: decode the encoded TAK stream, verify every frame CRC-24
    // and stored MD5 (if enabled), and confirm the decoded PCM matches the exact MD5 of
    // the perceptually quantized PCM written by the encoder.
    int verify_lossy_encoded(const std::string &tak_file, const std::string &expected_md5, bool check_stored_md5,
                             bool quiet) {
        std::string const decoded_file = tak_file + ".verify.wav";
        PartialOutputFile cleanup;
        cleanup.track(decoded_file);

        if (do_decode(tak_file, decoded_file, false, check_stored_md5, true, true) != 0) {
            std::cerr << "Verification failed: the encoded lossy stream does not decode.\n";
            return 1;
        }

        try {
            std::ifstream decoded(decoded_file, std::ios::binary);
            if (!decoded) throw std::runtime_error("could not reopen decoded file for verification");
            uint64_t left = takenc::read_wav_header(decoded).data_size;
            uint64_t total = left;
            takenc::MD5 decoded_md5;
            std::array<uint8_t, 1 << 16> buf{};
            while (left > 0) {
                auto const take = static_cast<size_t>(std::min<uint64_t>(buf.size(), left));
                decoded.read(reinterpret_cast<char *>(buf.data()), static_cast<std::streamsize>(take));
                if (static_cast<size_t>(decoded.gcount()) != take) {
                    throw std::runtime_error("decoded file ended before its declared PCM payload");
                }
                decoded_md5.update(buf.data(), take);
                left -= take;
            }
            decoded_md5.finalize();
            std::string const got = decoded_md5.to_string();
            if (!expected_md5.empty() && got != expected_md5) {
                std::cerr << "Verification failed: decoded lossy PCM MD5 mismatch: decoded " << got << ", encoded "
                          << expected_md5 << ".\n";
                return 1;
            }
            if (!quiet) {
                std::cout << "Verification passed: decoded lossy stream matches encoded PCM (" << total
                          << " bytes, MD5 " << got << ")\n";
            }
            return 0;
        } catch (const std::exception &e) {
            std::cerr << "Verification failed: " << e.what() << ".\n";
            return 1;
        }
    }

    bool configure_preset(const std::string &p, takenc::EncoderConfig &cfg) {
        // Support full TAK preset ladder: -p0..4, -p0e..4e, -p0m..4m, -pMax,
        // plus backward-compatible -p5 and -pE.
        cfg.max_lpc_mode = 50;
        cfg.test_filters = true;
        cfg.test_subframe_splits = true;
        cfg.max_frame_lpc_mode = 3;
        cfg.max_compression = false;
        cfg.try_size7 = true;
        cfg.try_mc_decorr = true;

        std::string norm = p;
        if (norm == "Max" || norm == "max") {
            norm = "4m";
        } else if (norm == "E" || norm == "e") {
            norm = "4e";
        } else if (norm == "5") {
            cfg.preset = 5;
            cfg.eval_level = 2;
            cfg.max_filter_order_idx = 14;
            cfg.try_burg = true;
            cfg.try_tukey = true;
            cfg.exact_frame_candidates = 8;
            cfg.refinement_passes = 2;
            cfg.refinement_taps = 48;
            cfg.max_compression = true;
            return true;
        }

        if (norm.empty() || norm.size() > 2) return false;
        if (norm[0] < '0' || norm[0] > '4') return false;

        int const base = norm[0] - '0';
        int eval = 0;
        if (norm.size() == 2) {
            char const suf = static_cast<char>(std::tolower(static_cast<unsigned char>(norm[1])));
            if (suf == 'e')
                eval = 1;
            else if (suf == 'm')
                eval = 2;
            else
                return false;
        }

        cfg.preset = base;
        cfg.eval_level = eval;

        switch (base) {
        case 0:
            cfg.max_filter_order_idx = (eval == 0) ? 3 : 4; // 16 / 24 taps
            cfg.try_burg = (eval >= 1);
            cfg.try_tukey = false;
            cfg.exact_frame_candidates = (eval == 0) ? 1 : 2;
            cfg.refinement_passes = 0;
            cfg.refinement_taps = 0;
            break;
        case 1:
            cfg.max_filter_order_idx = (eval == 0) ? 4 : 5; // 24 / 32 taps
            cfg.try_burg = true;
            cfg.try_tukey = false;
            cfg.exact_frame_candidates = (eval == 0) ? 3 : 4;
            cfg.refinement_passes = (eval >= 2) ? 1 : 0;
            cfg.refinement_taps = (eval >= 2) ? 8 : 0;
            break;
        case 2:
            cfg.max_filter_order_idx = (eval == 0) ? 6 : 7; // 48 / 64 taps
            cfg.try_burg = true;
            cfg.try_tukey = true;
            cfg.exact_frame_candidates = (eval == 0) ? 4 : 5;
            cfg.refinement_passes = 1;
            cfg.refinement_taps = (eval >= 2) ? 16 : 8;
            break;
        case 3:
            cfg.max_filter_order_idx = (eval == 0) ? 9 : 10; // 96 / 128 taps
            cfg.try_burg = true;
            cfg.try_tukey = true;
            cfg.exact_frame_candidates = 5;
            cfg.refinement_passes = (eval >= 2) ? 2 : 1;
            cfg.refinement_taps = (eval >= 1) ? 24 : 16;
            break;
        case 4:
            cfg.max_filter_order_idx = (eval == 0) ? 11 : (eval == 1 ? 12 : 14); // 160 / 192 / 256 taps
            cfg.try_burg = true;
            cfg.try_tukey = true;
            cfg.exact_frame_candidates = (eval == 0) ? 6 : 8;
            cfg.refinement_passes = 2;
            cfg.refinement_taps = (eval == 0) ? 24 : (eval == 1 ? 32 : 48);
            cfg.max_compression = (eval >= 2);
            break;
        default:
            return false;
        }
        return true;
    }

    int do_encode(const std::string &input_file, const std::string &output_file, const takenc::EncoderConfig &cfg,
                  bool quiet, std::string *warning, StreamHashCapture *hashes) {
        bool const from_stdin = (input_file == "-");
        bool const to_stdout = (output_file == "-");

        const takenc::EncoderConfig &eff_cfg = cfg;
        if (from_stdin) {
            set_binary_mode(stdin);
        }
        if (to_stdout) {
            set_binary_mode(stdout);
            quiet = true;
        }

        std::string const corr_path =
            eff_cfg.write_correction ? (eff_cfg.correction_file.empty() ? (output_file + "c") : eff_cfg.correction_file)
                                     : std::string();

        try {
            takenc::EncodeResult result;
            std::optional<ProgressLine> progress_line(std::in_place, !quiet);
            takenc::ProgressCallback const progress = hashes != nullptr && hashes->progress
                                                          ? share_callback<int64_t>(*hashes)
                                                          : progress_line->callback<int64_t>();
            if (!from_stdin && !to_stdout && hashes != nullptr && !eff_cfg.write_correction &&
                (hashes->want_source || hashes->want_output)) {
                std::optional<SharedDualMd5> dual_md5;
                SharedDualMd5 *dual_ptr = nullptr;
                if (hashes->want_source && hashes->want_output) {
                    dual_md5.emplace();
                    dual_ptr = &(*dual_md5);
                }
                std::optional<HashingInputStreambuf> hash_in_buf;
                std::unique_ptr<std::istream> hash_in_stream;
                std::ifstream plain_in;
                std::istream *in_ptr = nullptr;
                if (hashes->want_source) {
                    hash_in_buf.emplace(hashes->expected_source_size, hashes->want_sample, nullptr, dual_ptr);
                    if (!hash_in_buf->open(path_from_utf8(input_file)))
                        throw std::runtime_error("Could not open WAV file");
                    hash_in_stream = std::make_unique<std::istream>(&(*hash_in_buf));
                    in_ptr = hash_in_stream.get();
                } else {
                    plain_in.open(path_from_utf8(input_file), std::ios::binary);
                    if (!plain_in) throw std::runtime_error("Could not open WAV file");
                    in_ptr = &plain_in;
                }

                PartialOutputFile out_guard;
                std::string const write_dest =
                    hashes->direct_output ? output_file : make_sibling_temp_path(output_file);
                if (!hashes->direct_output) out_guard.track(write_dest);
                std::optional<HashingOutputStreambuf> hash_out_buf;
                {
                    if (hashes->want_output) {
                        hash_out_buf.emplace(dual_ptr);
                        if (!hash_out_buf->open(path_from_utf8(write_dest))) {
                            throw std::runtime_error("Could not open TAK file for writing");
                        }
                        std::ostream out_stream(&(*hash_out_buf));
                        result = takenc::Encoder::encode_stream(*in_ptr, out_stream, eff_cfg, progress, nullptr);
                        out_stream.flush();
                        bool const closed = hash_out_buf->close();
                        if (!out_stream || !closed) throw std::runtime_error("Failed writing TAK output file");
                    } else {
                        std::ofstream file_out(path_from_utf8(write_dest), std::ios::binary | std::ios::trunc);
                        if (!file_out) throw std::runtime_error("Could not open TAK file for writing");
                        result = takenc::Encoder::encode_stream(*in_ptr, file_out, eff_cfg, progress, nullptr);
                        file_out.flush();
                        if (!file_out) throw std::runtime_error("Failed writing TAK output file");
                    }
                }
                if (!hashes->direct_output) {
                    atomic_replace_file(write_dest, output_file);
                    out_guard.keep();
                }
                if (hashes->want_output) {
                    std::error_code sz_ec;
                    uintmax_t const out_sz = std::filesystem::file_size(path_from_utf8(output_file), sz_ec);
                    if (!sz_ec) {
                        (void)hash_out_buf->finish(static_cast<uint64_t>(out_sz), hashes->output_hash);
                    }
                }
                if (hashes->want_source) {
                    (void)hash_in_buf->finish(hashes->expected_source_size, hashes->source_correction,
                                              hashes->source_hash, hashes->sample_hash);
                }
            } else if (!from_stdin && !to_stdout) {
                result = takenc::Encoder::encode_file(input_file.c_str(), output_file.c_str(), eff_cfg, progress);
            } else {
                std::ifstream file_in;
                std::istream *in_ptr = &std::cin;
                if (!from_stdin) {
                    file_in.open(input_file, std::ios::binary);
                    if (!file_in) throw std::runtime_error("Could not open WAV file");
                    in_ptr = &file_in;
                }

                PartialOutputFile out_guard;
                PartialOutputFile corr_guard;
                std::string tmp_out_path;
                std::string tmp_corr_path;
                {
                    std::ofstream file_out;
                    std::ofstream corr_out;
                    std::ostream *out_ptr = &std::cout;
                    std::ostream *corr_ptr = nullptr;

                    if (!to_stdout) {
                        tmp_out_path = make_sibling_temp_path(output_file);
                        file_out.open(tmp_out_path, std::ios::binary | std::ios::trunc);
                        if (!file_out) throw std::runtime_error("Could not open TAK file for writing");
                        out_guard.track(tmp_out_path);
                        out_ptr = &file_out;
                    }
                    if (eff_cfg.write_correction) {
                        if (corr_path.empty() || corr_path == "-") {
                            throw std::runtime_error("Specify -c=<path> when writing a hybrid .takc correction file");
                        }
                        if (!to_stdout && corr_path == output_file) {
                            throw std::runtime_error(
                                "Hybrid correction file path cannot equal the main TAK output path");
                        }
                        tmp_corr_path = make_sibling_temp_path(corr_path);
                        corr_out.open(tmp_corr_path, std::ios::binary | std::ios::trunc);
                        if (!corr_out) throw std::runtime_error("Could not open TAKC correction file for writing");
                        corr_guard.track(tmp_corr_path);
                        corr_ptr = &corr_out;
                    }

                    result = takenc::Encoder::encode_stream(*in_ptr, *out_ptr, eff_cfg, progress, corr_ptr);
                    if (!to_stdout) {
                        file_out.flush();
                        if (!file_out) throw std::runtime_error("Failed writing TAK output file");
                    }
                    if (corr_ptr != nullptr) {
                        corr_out.flush();
                        if (!corr_out) throw std::runtime_error("Failed writing TAKC correction file");
                    }
                }
                if (!to_stdout) {
                    atomic_replace_file(tmp_out_path, output_file);
                    out_guard.keep();
                }
                if (eff_cfg.write_correction) {
                    atomic_replace_file(tmp_corr_path, corr_path);
                    corr_guard.keep();
                }
            }
            progress_line.reset();

            if (result.unstored_wave_bytes > 0u) {
                std::string const text = "Warning: " + std::to_string(result.unstored_wave_bytes) +
                                         " bytes of other WAV chunks after the audio are not stored; a .tak file holds "
                                         "up to 1 MiB of them (-wm), a .takx file up to 256 MiB";
                if (warning != nullptr) {
                    *warning = text;
                } else {
                    std::cerr << text << ".\n";
                }
            }

            if (!quiet) {
                if (result.lossy) {
                    std::cout << "Psychoacoustic lossy (-lossy" << eff_cfg.lossy_quality << "): avg shift "
                              << std::fixed << std::setprecision(2) << result.avg_shift_bits << " bits/sample, RMS SNR "
                              << std::setprecision(1) << result.snr_db << " dB";
                    if (eff_cfg.write_md5 || result.has_correction)
                        std::cout << "\nLossy MD5: " << result.md5 << "\n";
                    else
                        std::cout << "\n";
                    if (result.has_correction) {
                        std::cout << "Hybrid correction (.takc): " << corr_path
                                  << "\nOriginal lossless MD5: " << result.orig_md5 << "\nExact WAV reconstruction: "
                                  << (result.exact_file_reconstructible ? "guaranteed" : "PCM only") << "\n";
                    }
                } else {
                    if (eff_cfg.write_md5) std::cout << "MD5: " << result.md5 << "\n";
                    if (eff_cfg.require_exact_file) {
                        std::cout << "Exact WAV reconstruction: guaranteed\n";
                    }
                }
            }

            if (eff_cfg.verify) {
                if (!quiet) std::cout << "\nVerifying the encode...\n";
                int vrc = 0;
                if (eff_cfg.lossy_quality >= 0 && eff_cfg.write_correction) {
                    vrc = verify_lossy_encoded(output_file, result.md5, true, quiet);
                    if (vrc == 0) {
                        vrc = verify_encoded(input_file, output_file, eff_cfg.ignore_header_size, true, quiet, false,
                                             corr_path);
                    }
                } else if (eff_cfg.lossy_quality >= 0) {
                    vrc = verify_lossy_encoded(output_file, result.md5, eff_cfg.write_md5, quiet);
                } else {
                    vrc = verify_encoded(input_file, output_file, eff_cfg.ignore_header_size, eff_cfg.write_md5, quiet,
                                         true);
                }
                if (vrc != 0) {
                    std::cerr << "The output file was written but is not trusted.\n";
                    return 1;
                }
            }
        } catch (const std::exception &e) {
            std::cerr << "Error: " << e.what() << "\n";
            return 1;
        }

        return 0;
    }

} // namespace takc_cli
