// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/cli/takc.cpp
#include "takc_cli.hpp"

namespace takc_cli {

    bool has_takx_ext(const std::string &path) {
        if (path.size() < 5) return false;
        std::string ext = path.substr(path.size() - 5);
        for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return ext == ".takx";
    }

    static std::string takx_hex16(const std::array<uint8_t, 16> &digest) {
        static constexpr char kHex[] = "0123456789abcdef";
        std::string s(32, '0');
        for (size_t i = 0; i < 16; ++i) {
            s[2 * i] = kHex[(digest[i] >> 4) & 0xFu];
            s[2 * i + 1] = kHex[digest[i] & 0xFu];
        }
        return s;
    }

    int do_takx_file_info(const std::string &input_file, bool no_correction, const std::string &explicit_corr) {
        try {
            bool const from_stdin = (input_file == "-");
            takx::TakxStreamInfo info;
            uint64_t fsize = 0;
            uint64_t csize = 0;
            bool has_corr = false;
            std::string corr_path;
            if (from_stdin) {
                set_binary_mode(stdin);
                info = takx::TakxCodec::inspect_stream(std::cin);
            } else {
                info = takx::TakxCodec::inspect_file(input_file);
                if (info.trailing_bytes > 0u) std::cerr << trailing_bytes_warning(info.trailing_bytes) << ".\n";
                std::error_code ec;
                fsize = std::filesystem::file_size(input_file, ec);
                if (!no_correction) {
                    corr_path = explicit_corr.empty() ? (input_file + "c") : explicit_corr;
                    if (std::filesystem::exists(corr_path, ec)) {
                        has_corr = true;
                        csize = std::filesystem::file_size(corr_path, ec);
                    }
                }
            }
            double const dur = info.sample_rate > 0
                                   ? static_cast<double>(info.total_samples) / static_cast<double>(info.sample_rate)
                                   : 0.0;
            uint64_t const pcm_bytes = info.total_samples * static_cast<uint64_t>(info.channels) *
                                       static_cast<uint64_t>(info.bits_per_sample / 8u);
            double const pct = (pcm_bytes > 0 && fsize > 0)
                                   ? (100.0 * static_cast<double>(fsize) / static_cast<double>(pcm_bytes))
                                   : 0.0;
            std::cout << "Format:               TAK-X " << takx::kFormatVersionString << " (TKX2 container v"
                      << static_cast<int>(info.version) << ")\n"
                      << "Mode:                 "
                      << (info.is_lossy
                              ? (has_corr
                                     ? ("Hybrid Lossless (-lossy" + std::to_string(info.lossy_quality) + " + .takxc)")
                                     : ("Psychoacoustic Lossy (-lossy" + std::to_string(info.lossy_quality) + ")"))
                              : "Bit-Exact Lossless")
                      << "\n"
                      << "Sample format:        " << takx::format_name(info.format) << "\n"
                      << "Audio:                " << info.sample_rate << " Hz, " << info.channels << " ch, "
                      << static_cast<int>(info.bits_per_sample) << "-bit\n"
                      << "Samples:              " << info.total_samples << " (" << std::fixed << std::setprecision(3)
                      << dur << " s)\n"
                      << "Frames:               " << info.total_frames << "\n"
                      << "Seek table:           " << (info.has_seek_table ? "Yes" : "No");
            if (!info.seek_table.empty()) std::cout << " (" << info.seek_table.size() << " entries, 64-bit O(1))";
            std::cout << "\n"
                      << "Wave metadata:        " << (info.has_wave_meta ? "Yes" : "No") << " (exact WAV/RF64: "
                      << ((info.exact_file_reconstructible || has_corr) ? "guaranteed" : "PCM only") << ")\n";
            if (fsize > 0) {
                std::cout << "File size:            " << fsize << " bytes (" << std::fixed << std::setprecision(2)
                          << pct << " % of raw PCM)\n";
                if (has_corr) {
                    double const tot_pct =
                        pcm_bytes > 0 ? (100.0 * static_cast<double>(fsize + csize) / static_cast<double>(pcm_bytes))
                                      : 0.0;
                    std::cout << "Correction (.takxc):  " << csize << " bytes (total hybrid: " << (fsize + csize)
                              << " bytes, " << std::fixed << std::setprecision(2) << tot_pct << " %)\n";
                }
            }
            if (info.has_md5) {
                std::cout << "PCM MD5:              " << takx_hex16(info.md5) << "\n";
            }
            if (!info.tags.empty()) {
                std::cout << "Tags:                 " << info.tags.size() << " item(s)\n";
                for (const auto &[k, v] : info.tags) {
                    std::string lk = k;
                    for (char &c : lk) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    bool const is_pic = (lk == "metadata_block_picture");
                    bool const is_cue = (lk == "metadata_block_cuesheet");
                    size_t pos = 0u;
                    while (true) {
                        size_t const nul = v.find('\0', pos);
                        std::string const part = (nul == std::string::npos) ? v.substr(pos) : v.substr(pos, nul - pos);
                        if (is_pic) {
                            std::cout << "  " << k << " = <embedded picture: " << part.size() << " byte(s) base64>\n";
                        } else if (is_cue) {
                            std::cout << "  " << k << " = <embedded cuesheet: " << part.size() << " byte(s) base64>\n";
                        } else {
                            std::cout << "  " << k << " = " << part << "\n";
                        }
                        if (nul == std::string::npos) break;
                        pos = nul + 1u;
                    }
                }
            }
            return 0;
        } catch (const std::exception &e) {
            std::cerr << "Error: " << e.what() << "\n";
            return 1;
        }
    }

    int do_takx_encode(const std::string &input_file, const std::string &output_file, const takenc::EncoderConfig &cfg,
                       bool no_pitch, bool no_sparse, bool no_nlms, bool no_adaptive, bool quiet,
                       StreamHashCapture *hashes) {
        try {
            bool const from_stdin = (input_file == "-");
            bool const to_stdout = (output_file == "-");
            if (from_stdin) set_binary_mode(stdin);
            if (to_stdout) {
                set_binary_mode(stdout);
                quiet = true;
            }

            takx::TakxConfig xcfg;
            xcfg.preset = std::clamp(cfg.preset, 0, 4);
            xcfg.extra_search = (cfg.eval_level >= 1) || cfg.max_compression;
            xcfg.max_compression = (cfg.eval_level >= 2) || cfg.max_compression;
            xcfg.threads = cfg.threads;
            xcfg.decode_complexity_lambda = cfg.decode_complexity_lambda;
            xcfg.max_decode_taps = cfg.max_decode_taps;
            xcfg.write_seek_table = true;
            xcfg.write_md5 = true;
            xcfg.wave_metadata_mode = (cfg.wave_metadata_mode == 0) ? 0 : 1;
            xcfg.require_exact_file = cfg.require_exact_file;
            xcfg.enable_pitch = !no_pitch;
            xcfg.enable_sparse = !no_sparse;
            xcfg.enable_nlms = !no_nlms;
            xcfg.enable_adaptive_frames = !no_adaptive;
            xcfg.ignore_header_size = cfg.ignore_header_size;
            xcfg.lossy_quality = cfg.lossy_quality;
            xcfg.write_correction = cfg.write_correction;
            xcfg.correction_file = cfg.correction_file;
            xcfg.tags = cfg.ape_tags;

            std::string const corr_path =
                (xcfg.lossy_quality >= 0 && xcfg.write_correction)
                    ? (xcfg.correction_file.empty() ? (output_file + "c") : xcfg.correction_file)
                    : std::string{};

            auto const t0 = std::chrono::steady_clock::now();
            std::optional<ProgressLine> progress(std::in_place, !quiet);
            xcfg.progress = hashes != nullptr && hashes->progress ? share_callback<uint64_t>(*hashes)
                                                                  : progress->callback<uint64_t>();
            takx::TakxEncodeResult res;
            if (from_stdin || to_stdout) {
                PartialOutputFile out_guard;
                PartialOutputFile corr_guard;
                std::string tmp_out_path;
                std::string tmp_corr_path;
                {
                    std::ifstream ifs;
                    std::ofstream ofs;
                    std::ofstream corr_ofs;
                    uint64_t fsize = 0;
                    std::istream *in_ptr = &std::cin;
                    std::ostream *out_ptr = &std::cout;
                    std::ostream *corr_ptr = nullptr;
                    if (!from_stdin) {
                        ifs.open(input_file, std::ios::binary);
                        if (!ifs) throw std::runtime_error("cannot open input file: " + input_file);
                        ifs.seekg(0, std::ios::end);
                        fsize = static_cast<uint64_t>(ifs.tellg());
                        ifs.seekg(0, std::ios::beg);
                        in_ptr = &ifs;
                    }
                    if (!to_stdout) {
                        tmp_out_path = make_sibling_temp_path(output_file);
                        out_guard.track(tmp_out_path);
                        ofs.open(tmp_out_path, std::ios::binary | std::ios::trunc);
                        if (!ofs) throw std::runtime_error("cannot create output file: " + output_file);
                        out_ptr = &ofs;
                    }
                    if (xcfg.lossy_quality >= 0 && xcfg.write_correction) {
                        if (corr_path.empty() || corr_path == "-") {
                            throw std::runtime_error(
                                "Specify -c=<path> when writing a hybrid .takxc correction file with stdout");
                        }
                        tmp_corr_path = make_sibling_temp_path(corr_path);
                        corr_guard.track(tmp_corr_path);
                        corr_ofs.open(tmp_corr_path, std::ios::binary | std::ios::trunc);
                        if (!corr_ofs) throw std::runtime_error("cannot create .takxc correction file: " + corr_path);
                        corr_ptr = &corr_ofs;
                    }
                    res = takx::TakxCodec::encode_stream(*in_ptr, *out_ptr, xcfg, fsize, corr_ptr);
                    if (!to_stdout) {
                        ofs.flush();
                        if (!ofs) throw std::runtime_error("failed writing output file: " + output_file);
                    }
                    if (corr_ptr != nullptr) {
                        corr_ofs.flush();
                        if (!corr_ofs) throw std::runtime_error("failed writing .takxc correction file: " + corr_path);
                    }
                }
                if (!tmp_out_path.empty()) {
                    atomic_replace_file(tmp_out_path, output_file);
                    out_guard.keep();
                }
                if (!tmp_corr_path.empty()) {
                    atomic_replace_file(tmp_corr_path, corr_path);
                    corr_guard.keep();
                }
            } else if (hashes != nullptr && (hashes->want_source || hashes->want_output) &&
                       !(xcfg.lossy_quality >= 0 && xcfg.write_correction)) {
                std::filesystem::path const in_path = path_from_utf8(input_file);
                std::error_code sz_ec;
                uintmax_t const raw_fsize = std::filesystem::file_size(in_path, sz_ec);

                std::optional<SharedDualMd5> dual_md5;
                SharedDualMd5 *dual_ptr = nullptr;
                if (hashes->want_source && hashes->want_output) {
                    dual_md5.emplace();
                    dual_ptr = &(*dual_md5);
                }

                std::optional<HashingInputStreambuf> hash_in_buf;
                std::unique_ptr<std::istream> hash_in_stream;
                std::ifstream plain_ifs;
                std::vector<char> plain_in_buf;
                std::istream *in_ptr = nullptr;
                uint64_t fsize = 0;

                if (hashes->want_source) {
                    hash_in_buf.emplace(hashes->expected_source_size, hashes->want_sample, nullptr, dual_ptr);
                    if (!hash_in_buf->open(in_path)) {
                        throw std::runtime_error("TAK-X: cannot open input WAV file: " + input_file);
                    }
                    hash_in_stream = std::make_unique<std::istream>(&(*hash_in_buf));
                    in_ptr = hash_in_stream.get();
                    if (!sz_ec) {
                        fsize = static_cast<uint64_t>(raw_fsize);
                    } else {
                        in_ptr->seekg(0, std::ios::end);
                        fsize = static_cast<uint64_t>(in_ptr->tellg());
                        in_ptr->seekg(0, std::ios::beg);
                    }
                } else {
                    plain_in_buf.resize(size_t{512} * 1024u);
                    plain_ifs.rdbuf()->pubsetbuf(plain_in_buf.data(),
                                                 static_cast<std::streamsize>(plain_in_buf.size()));
                    plain_ifs.open(in_path, std::ios::binary);
                    if (!plain_ifs) throw std::runtime_error("TAK-X: cannot open input WAV file: " + input_file);
                    if (!sz_ec) {
                        fsize = static_cast<uint64_t>(raw_fsize);
                    } else {
                        plain_ifs.seekg(0, std::ios::end);
                        fsize = static_cast<uint64_t>(plain_ifs.tellg());
                        plain_ifs.seekg(0, std::ios::beg);
                    }
                    in_ptr = &plain_ifs;
                }

                PartialOutputFile out_guard;
                std::string const write_dest =
                    hashes->direct_output ? output_file : make_sibling_temp_path(output_file);
                if (!hashes->direct_output) out_guard.track(write_dest);
                {
                    std::filesystem::path const write_path = path_from_utf8(write_dest);
                    if (hashes->want_output) {
                        HashingOutputStreambuf hash_out_buf(dual_ptr);
                        if (!hash_out_buf.open(write_path)) {
                            throw std::runtime_error("TAK-X: cannot create output TAK-X file: " + output_file);
                        }
                        std::ostream out_stream(&hash_out_buf);
                        res = takx::TakxCodec::encode_stream(*in_ptr, out_stream, xcfg, fsize, nullptr);
                        out_stream.flush();
                        bool const closed = hash_out_buf.close();
                        if (!out_stream || !closed) {
                            throw std::runtime_error("TAK-X: failed writing output TAK-X file: " + output_file);
                        }
                        (void)hash_out_buf.finish(res.output_bytes, hashes->output_hash);
                    } else {
                        std::vector<char> out_io_buf(size_t{512} * 1024u);
                        std::ofstream ofs;
                        ofs.rdbuf()->pubsetbuf(out_io_buf.data(), static_cast<std::streamsize>(out_io_buf.size()));
                        ofs.open(write_path, std::ios::binary | std::ios::trunc);
                        if (!ofs) throw std::runtime_error("TAK-X: cannot create output TAK-X file: " + output_file);
                        res = takx::TakxCodec::encode_stream(*in_ptr, ofs, xcfg, fsize, nullptr);
                        ofs.flush();
                        if (!ofs) throw std::runtime_error("TAK-X: failed writing output TAK-X file: " + output_file);
                    }
                }
                if (!hashes->direct_output) {
                    atomic_replace_file(write_dest, output_file);
                    out_guard.keep();
                }
                if (hashes->want_source) {
                    (void)hash_in_buf->finish(hashes->expected_source_size, hashes->source_correction,
                                              hashes->source_hash, hashes->sample_hash);
                }
            } else {
                res = takx::TakxCodec::encode_file(input_file, output_file, xcfg);
            }
            progress.reset();
            auto const t1 = std::chrono::steady_clock::now();
            double const sec = std::chrono::duration<double>(t1 - t0).count();

            if (!quiet) {
                double const ratio =
                    res.input_pcm_bytes > 0
                        ? (100.0 * static_cast<double>(res.output_bytes) / static_cast<double>(res.input_pcm_bytes))
                        : 0.0;
                std::cout << "TAK-X encoded: " << res.output_bytes << " bytes (" << std::fixed << std::setprecision(2)
                          << ratio << " % of PCM) in " << std::setprecision(3) << sec << " s\n"
                          << "  Frames: " << res.total_frames << " | Avg decode MACs/sample: " << std::setprecision(1)
                          << res.avg_decode_macs << " | NLMS ch: " << res.nlms_channels
                          << " | LTP pitch sf: " << res.pitch_subframes << " | Sparse sf: " << res.sparse_subframes
                          << " | Delay-FIR fr: " << res.delay_fir_frames << "\n"
                          << "  Encode work: " << res.enc_work.total_macs()
                          << " MACs (lpc=" << res.enc_work.lpc_search_macs
                          << ", polish=" << res.enc_work.parcor_polish_macs << ", nlms=" << res.enc_work.nlms_macs
                          << ", decorr=" << res.enc_work.decorr_macs
                          << ") | candidates: " << res.enc_work.total_candidates()
                          << " (lpc=" << res.enc_work.lpc_candidates
                          << ", polish=" << res.enc_work.parcor_polish_candidates
                          << ", nlms=" << res.enc_work.nlms_candidates << ", rans=" << res.enc_work.rans_candidates
                          << ") | plan: " << res.enc_work.rans_plan_ops << " ops (" << res.enc_work.rans_plan_calls
                          << " calls)\n";
                if (res.lossy) {
                    std::cout << "  Psychoacoustic (-lossy" << xcfg.lossy_quality << "): avg shift "
                              << std::setprecision(2) << res.avg_shift_bits << " b/s, SNR " << std::setprecision(1)
                              << res.snr_db << " dB | Lossy MD5: " << takx_hex16(res.md5) << "\n";
                    if (res.has_correction) {
                        std::cout << "  Hybrid correction (.takxc): " << corr_path << " (" << res.correction_bytes
                                  << " B) | Lossless MD5: " << takx_hex16(res.orig_md5) << "\n";
                    }
                } else {
                    std::cout << "  PCM MD5: " << takx_hex16(res.md5)
                              << " | Exact WAV/RF64: " << (res.exact_file_reconstructible ? "guaranteed" : "PCM only")
                              << "\n";
                }
            }

            if (cfg.verify) {
                if (!quiet) std::cout << "Verifying TAK-X encode...\n";
                takx::TakxDecodeOptions vopts;
                vopts.verify_only = true;
                vopts.verify_md5 = true;
                vopts.threads = cfg.threads;
                if (res.has_correction) {
                    vopts.require_correction = true;
                    vopts.correction_file = corr_path;
                } else {
                    vopts.ignore_correction = true;
                }
                {
                    ProgressLine verify_progress(!quiet);
                    vopts.progress = verify_progress.callback<uint64_t>();
                    takx::TakxCodec::decode_file(output_file, {}, vopts);
                }
                if (!quiet) std::cout << "Verification OK (CRC-32 + MD5 verified).\n";
            }
            return 0;
        } catch (const std::exception &e) {
            std::cerr << "Error: " << e.what() << "\n";
            return 1;
        }
    }

    std::string trailing_bytes_warning(uint64_t bytes) {
        return "Warning: " + std::to_string(bytes) + " byte(s) after the end of the TAK-X stream are ignored";
    }

    static uint64_t count_rest_of_stdin() {
        std::vector<char> buf(65536);
        uint64_t count = 0;
        while (std::cin.read(buf.data(), static_cast<std::streamsize>(buf.size())), std::cin.gcount() > 0) {
            count += static_cast<uint64_t>(std::cin.gcount());
        }
        return count;
    }

    int do_takx_decode(const std::string &input_file, const std::string &output_file, bool test_only, bool quiet,
                       bool no_correction, const std::string &explicit_corr_file, bool require_correction, int threads,
                       const std::string &seek_spec, bool recover_damaged, std::string *warning,
                       const std::atomic<bool> *cancel, StreamHashCapture *hashes) {
        try {
            bool const from_stdin = (input_file == "-");
            bool const to_stdout = (!test_only && output_file == "-");
            if (from_stdin) set_binary_mode(stdin);
            if (to_stdout) {
                set_binary_mode(stdout);
                quiet = true;
            }

            takx::TakxDecodeOptions opts;
            opts.verify_only = test_only;
            opts.verify_md5 = seek_spec.empty();
            opts.restore_wave_meta = seek_spec.empty();
            opts.threads = threads;
            opts.ignore_correction = no_correction;
            opts.require_correction = require_correction;
            opts.recover_damaged = recover_damaged;
            opts.correction_file = explicit_corr_file;

            if (!seek_spec.empty()) {
                if (from_stdin) {
                    std::cerr << "Error: --seek requires a seekable .takx file input.\n";
                    return 1;
                }
                size_t const colon = seek_spec.find(':');
                std::string const s_part = (colon == std::string::npos) ? seek_spec : seek_spec.substr(0, colon);
                std::string const e_part = (colon == std::string::npos) ? std::string() : seek_spec.substr(colon + 1);
                bool const uses_seconds = (!s_part.empty() && (s_part.back() == 's' || s_part.back() == 'S')) ||
                                          (!e_part.empty() && (e_part.back() == 's' || e_part.back() == 'S'));
                uint64_t s_start = 0, s_end = 0;
                if (uses_seconds) {
                    takx::TakxStreamInfo info = takx::TakxCodec::inspect_file(input_file);
                    if (!parse_seek_range(seek_spec, static_cast<int>(info.sample_rate), info.total_samples, s_start,
                                          s_end)) {
                        std::cerr << "Error: invalid --seek range '" << seek_spec << "'.\n";
                        return 1;
                    }
                    opts.has_range = true;
                    opts.start_sample = s_start;
                    opts.has_end_sample = true;
                    opts.end_sample = s_end;
                } else {
                    if (!parse_seek_position(s_part, 0, s_start)) {
                        std::cerr << "Error: invalid --seek range '" << seek_spec << "'.\n";
                        return 1;
                    }
                    opts.has_range = true;
                    opts.start_sample = s_start;
                    if (!e_part.empty()) {
                        if (!parse_seek_position(e_part, 0, s_end)) {
                            std::cerr << "Error: invalid --seek range '" << seek_spec << "'.\n";
                            return 1;
                        }
                        opts.has_end_sample = true;
                        opts.end_sample = s_end;
                    } else {
                        opts.has_end_sample = false;
                    }
                }
                opts.verify_md5 = false;
            }

            auto const t0 = std::chrono::steady_clock::now();
            std::optional<ProgressLine> progress(std::in_place, !quiet);
            opts.progress = hashes != nullptr && hashes->progress ? share_callback<uint64_t>(*hashes)
                                                                  : progress->callback<uint64_t>();
            if (cancel != nullptr) {
                opts.progress = [cancel, show = std::move(opts.progress)](uint64_t done, uint64_t total) {
                    if (cancel->load(std::memory_order_relaxed)) throw std::runtime_error("interrupted");
                    if (show) show(done, total);
                };
            }
            takx::TakxDecodeResult res;
            if (from_stdin || to_stdout) {
                PartialOutputFile out_guard;
                std::string tmp_out_path;
                {
                    std::ifstream ifs;
                    std::ofstream ofs;
                    std::ifstream corr_ifs;
                    std::istream *in_ptr = &std::cin;
                    std::ostream *out_ptr = test_only ? nullptr : &std::cout;
                    std::istream *corr_ptr = nullptr;
                    if (!from_stdin) {
                        ifs.open(input_file, std::ios::binary);
                        if (!ifs) throw std::runtime_error("cannot open input file: " + input_file);
                        in_ptr = &ifs;
                    }
                    if (!test_only && !to_stdout) {
                        tmp_out_path = make_sibling_temp_path(output_file);
                        out_guard.track(tmp_out_path);
                        ofs.open(tmp_out_path, std::ios::binary | std::ios::trunc);
                        if (!ofs) throw std::runtime_error("cannot create output file: " + output_file);
                        out_ptr = &ofs;
                    }
                    if (!no_correction) {
                        std::string const cand = !explicit_corr_file.empty()
                                                     ? explicit_corr_file
                                                     : (!from_stdin ? (input_file + "c") : std::string{});
                        if (!cand.empty()) {
                            corr_ifs.open(cand, std::ios::binary);
                            if (corr_ifs)
                                corr_ptr = &corr_ifs;
                            else if (require_correction || !explicit_corr_file.empty()) {
                                throw std::runtime_error("TAK-X: required .takxc correction file not found: " + cand);
                            }
                        } else if (require_correction) {
                            throw std::runtime_error("TAK-X: specify -c=<path> when decoding hybrid .takx from stdin");
                        }
                    }
                    res = takx::TakxCodec::decode_stream(*in_ptr, out_ptr, opts, corr_ptr);
                    if (from_stdin) res.info.trailing_bytes = count_rest_of_stdin();
                    if (!test_only && !to_stdout) {
                        ofs.flush();
                        if (!ofs) throw std::runtime_error("failed writing decoded WAV file: " + output_file);
                    }
                }
                if (!tmp_out_path.empty()) {
                    atomic_replace_file(tmp_out_path, output_file);
                    out_guard.keep();
                }
            } else if (!test_only && seek_spec.empty() && hashes != nullptr &&
                       (hashes->want_source || hashes->want_output)) {
                std::filesystem::path const in_path = path_from_utf8(input_file);
                std::optional<SharedDualMd5> dual_md5;
                SharedDualMd5 *dual_ptr = nullptr;
                if (hashes->want_source && hashes->want_output) {
                    dual_md5.emplace();
                    dual_ptr = &(*dual_md5);
                }

                std::optional<HashingInputStreambuf> hash_in_buf;
                std::unique_ptr<std::istream> hash_in_stream;
                std::ifstream plain_ifs;
                std::vector<char> plain_in_buf;
                std::istream *in_ptr = nullptr;

                if (hashes->want_source) {
                    hash_in_buf.emplace(hashes->expected_source_size, hashes->want_sample, cancel, dual_ptr);
                    if (!hash_in_buf->open(in_path)) {
                        throw std::runtime_error("TAK-X: cannot open input file: " + input_file);
                    }
                    hash_in_stream = std::make_unique<std::istream>(&(*hash_in_buf));
                    in_ptr = hash_in_stream.get();
                } else {
                    plain_in_buf.resize(size_t{512} * 1024u);
                    plain_ifs.rdbuf()->pubsetbuf(plain_in_buf.data(),
                                                 static_cast<std::streamsize>(plain_in_buf.size()));
                    plain_ifs.open(in_path, std::ios::binary);
                    if (!plain_ifs) throw std::runtime_error("TAK-X: cannot open input file: " + input_file);
                    in_ptr = &plain_ifs;
                }

                std::ifstream corr_ifs;
                std::istream *corr_ptr = nullptr;
                if (!no_correction &&
                    (!hashes->source_correction.empty() || require_correction || !explicit_corr_file.empty())) {
                    bool is_lossy_hdr = true;
                    if (!require_correction && explicit_corr_file.empty()) {
                        char peek_hdr[34]{};
                        in_ptr->read(peek_hdr, 34);
                        if (in_ptr->gcount() == 34) {
                            is_lossy_hdr = (static_cast<uint8_t>(peek_hdr[5]) & 0x20u) != 0u;
                        }
                        in_ptr->clear();
                        in_ptr->seekg(0, std::ios::beg);
                    }
                    if (is_lossy_hdr || require_correction || !explicit_corr_file.empty()) {
                        std::string const cand = explicit_corr_file.empty() ? (input_file + "c") : explicit_corr_file;
                        corr_ifs.open(path_from_utf8(cand), std::ios::binary);
                        if (corr_ifs) {
                            corr_ptr = &corr_ifs;
                        } else if (require_correction || !explicit_corr_file.empty()) {
                            throw std::runtime_error("TAK-X: required .takxc correction file not found: " + cand);
                        }
                    }
                }

                PartialOutputFile out_guard;
                std::string const write_dest =
                    hashes->direct_output ? output_file : make_sibling_temp_path(output_file);
                if (!hashes->direct_output) out_guard.track(write_dest);
                std::filesystem::path const write_path = path_from_utf8(write_dest);
                std::optional<HashingOutputStreambuf> hash_out_buf;
                {
                    if (hashes->want_output) {
                        hash_out_buf.emplace(dual_ptr);
                        if (!hash_out_buf->open(write_path)) {
                            throw std::runtime_error("TAK-X: cannot create output WAV file: " + output_file);
                        }
                        std::ostream out_stream(&(*hash_out_buf));
                        res = takx::TakxCodec::decode_stream(*in_ptr, &out_stream, opts, corr_ptr);
                        out_stream.flush();
                        bool const closed = hash_out_buf->close();
                        if (!out_stream || !closed) {
                            throw std::runtime_error("TAK-X: failed writing output WAV file: " + output_file);
                        }
                    } else {
                        std::vector<char> out_io_buf(size_t{512} * 1024u);
                        std::ofstream ofs;
                        ofs.rdbuf()->pubsetbuf(out_io_buf.data(), static_cast<std::streamsize>(out_io_buf.size()));
                        ofs.open(write_path, std::ios::binary | std::ios::trunc);
                        if (!ofs) throw std::runtime_error("TAK-X: cannot create output WAV file: " + output_file);
                        res = takx::TakxCodec::decode_stream(*in_ptr, &ofs, opts, corr_ptr);
                        ofs.flush();
                        if (!ofs) throw std::runtime_error("TAK-X: failed writing output WAV file: " + output_file);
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
            } else {
                res = takx::TakxCodec::decode_file(input_file, output_file, opts);
            }
            progress.reset();
            auto const t1 = std::chrono::steady_clock::now();
            double const sec = std::chrono::duration<double>(t1 - t0).count();

            if (res.info.trailing_bytes > 0u) {
                std::string const text = trailing_bytes_warning(res.info.trailing_bytes);
                if (warning != nullptr) {
                    *warning = text;
                } else {
                    std::cerr << text << ".\n";
                }
            }

            bool const partial_recovery =
                recover_damaged && (res.damaged_frames > 0 || res.lost_samples > 0 || res.stream_damaged);
            if (partial_recovery) {
                double const lost_sec = res.info.sample_rate > 0 ? static_cast<double>(res.lost_samples) /
                                                                       static_cast<double>(res.info.sample_rate)
                                                                 : 0.0;
                std::cerr << "TAK-X recovery: " << res.damaged_frames << "/" << res.decoded_frames
                          << " damaged frame(s) replaced with silence (" << res.lost_samples << " samples, "
                          << std::fixed << std::setprecision(3) << lost_sec << " s lost)\n";
                size_t const shown = std::min<size_t>(res.lost_ranges.size(), size_t{32});
                for (size_t idx = 0; idx < shown; ++idx) {
                    const auto &lr = res.lost_ranges[idx];
                    std::cerr << "  Lost samples [" << lr.start_sample << ".." << (lr.start_sample + lr.n_samples)
                              << ") (" << lr.n_samples << " samples): " << lr.reason << "\n";
                }
                if (res.lost_ranges.size() > shown) {
                    std::cerr << "  ... (" << (res.lost_ranges.size() - shown) << " more range(s) omitted)\n";
                }
                return 2;
            }

            if (!quiet) {
                std::cout << (test_only ? "TAK-X test OK: " : "TAK-X decoded: ") << res.decoded_samples << " samples ("
                          << res.decoded_frames << " frames) in " << std::fixed << std::setprecision(3) << sec << " s";
                if (res.used_correction) std::cout << " [Hybrid .takxc lossless restored]";
                if (res.md5_verified) std::cout << " [CRC-32 + MD5 OK]";
                std::cout << "\n";
            }
            return 0;
        } catch (const std::exception &e) {
            if (cancel == nullptr || !cancel->load(std::memory_order_relaxed)) {
                std::cerr << "Error: " << e.what() << "\n";
            }
            return 1;
        }
    }

} // namespace takc_cli
