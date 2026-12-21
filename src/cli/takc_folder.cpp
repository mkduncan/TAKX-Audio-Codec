// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 mkduncan
#include "takc_cli.hpp"

#include <csignal>
#include <unordered_map>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace takc_cli {
    namespace {

        std::atomic<bool> g_folder_interrupted{false};

        extern "C" void handle_folder_signal(int) noexcept {
            g_folder_interrupted.store(true, std::memory_order_relaxed);
        }

#ifdef _WIN32
        BOOL WINAPI handle_folder_console_ctrl(DWORD ctrl_type) noexcept {
            switch (ctrl_type) {
            case CTRL_C_EVENT:
            case CTRL_BREAK_EVENT:
            case CTRL_CLOSE_EVENT:
                g_folder_interrupted.store(true, std::memory_order_relaxed);
                return TRUE;
            default:
                return FALSE;
            }
        }
#endif

        class InterruptGuard {
          public:
            InterruptGuard() noexcept {
                g_folder_interrupted.store(false, std::memory_order_relaxed);
                prev_int_ = std::signal(SIGINT, handle_folder_signal);
                prev_term_ = std::signal(SIGTERM, handle_folder_signal);
#ifdef _WIN32
                ctrl_installed_ = (SetConsoleCtrlHandler(handle_folder_console_ctrl, TRUE) != 0);
#endif
            }

            ~InterruptGuard() noexcept {
#ifdef _WIN32
                if (ctrl_installed_) {
                    (void)SetConsoleCtrlHandler(handle_folder_console_ctrl, FALSE);
                }
#endif
                if (prev_int_ != SIG_ERR) std::signal(SIGINT, prev_int_);
                if (prev_term_ != SIG_ERR) std::signal(SIGTERM, prev_term_);
            }

            InterruptGuard(const InterruptGuard &) = delete;
            InterruptGuard &operator=(const InterruptGuard &) = delete;

          private:
            using SigHandler = void (*)(int);
            SigHandler prev_int_ = SIG_ERR;
            SigHandler prev_term_ = SIG_ERR;
#ifdef _WIN32
            bool ctrl_installed_ = false;
#endif
        };

        bool is_temp_artifact_name(const std::string &filename) {
            return filename.find(".takc_tmp_") != std::string::npos || filename.find(".takx_tmp_") != std::string::npos;
        }

        bool is_supported_folder_input(takio::AudioFormat fmt, bool use_takx, const takio::RawAudioSpec &raw_spec) {
            switch (fmt) {
            case takio::AudioFormat::Unknown:
                return false;
            case takio::AudioFormat::Raw:
                return raw_spec.valid;
            case takio::AudioFormat::Tak:
                return use_takx;
            case takio::AudioFormat::Takx:
                return !use_takx;
            default:
                return true;
            }
        }

        bool is_path_within(const std::filesystem::path &candidate, const std::filesystem::path &ancestor) {
            std::filesystem::path::const_iterator ci = candidate.begin();
            std::filesystem::path::const_iterator ai = ancestor.begin();
            for (; ai != ancestor.end(); ++ai, ++ci) {
                if (ci == candidate.end() || *ci != *ai) return false;
            }
            return true;
        }

        bool is_valid_existing_tak(const std::string &dest_utf8, bool use_takx) {
            std::filesystem::path const dest_fs = path_from_utf8(dest_utf8);
            std::error_code ec;
            uintmax_t const sz = std::filesystem::file_size(dest_fs, ec);
            if (ec || sz == 0u) return false;
            if (use_takx) {
                try {
                    takx::TakxStreamInfo const info = takx::TakxCodec::inspect_file(dest_utf8);
                    return info.total_samples > 0u || info.total_frames == 0u;
                } catch (const std::exception &) {
                    return false;
                }
            }
            std::ifstream ifs(dest_fs, std::ios::binary);
            if (!ifs) return false;
            char magic[4]{};
            ifs.read(magic, 4);
            return ifs.gcount() == 4 && std::memcmp(magic, "tBaK", 4) == 0;
        }

        struct FolderEntry {
            std::filesystem::path src_fs;
            std::string src_utf8;
            std::string rel_utf8;
            std::filesystem::path dest_fs;
            std::string dest_utf8;
            std::string dest_key;
            takio::AudioFormat in_fmt = takio::AudioFormat::Unknown;
            uint64_t src_size = 0;
        };

        struct FolderFailure {
            std::string rel_path;
            std::string reason;
        };

        std::string normalize_collision_key(const std::filesystem::path &p) {
            std::string s = utf8_from_path(p.lexically_normal());
#ifdef _WIN32
            for (char &c : s) {
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                if (c == '\\') c = '/';
            }
#endif
            return s;
        }

        std::string format_percent_ratio(uint64_t after, uint64_t before) {
            if (before == 0u) return "0.00%";
            double const pct = 100.0 * static_cast<double>(after) / static_cast<double>(before);
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "%.2f%%", pct);
            return std::string(buf);
        }

    } // namespace

    int do_folder_convert(const FolderConvertOptions &opts) {
        std::filesystem::path const in_root = path_from_utf8(opts.input_dir);
        std::error_code ec;
        if (!std::filesystem::exists(in_root, ec) || !std::filesystem::is_directory(in_root, ec)) {
            std::cerr << "Error: input folder '" << opts.input_dir << "' does not exist or is not a directory.\n";
            return 1;
        }

        std::string const out_dir_utf8 = opts.output_dir.empty() ? opts.input_dir : opts.output_dir;
        std::filesystem::path const out_root = path_from_utf8(out_dir_utf8);
        if (std::filesystem::exists(out_root, ec) && !std::filesystem::is_directory(out_root, ec)) {
            std::cerr << "Error: output path '" << out_dir_utf8 << "' exists and is not a directory.\n";
            return 1;
        }

        std::filesystem::path const in_canon = std::filesystem::weakly_canonical(in_root, ec);
        std::filesystem::path const in_base = ec ? in_root.lexically_normal() : in_canon;
        ec.clear();
        std::filesystem::path const out_canon = std::filesystem::weakly_canonical(out_root, ec);
        std::filesystem::path const out_base = ec ? out_root.lexically_normal() : out_canon;
        ec.clear();

        bool const out_nested_in_in = (out_base != in_base) && is_path_within(out_base, in_base);
        std::string const out_ext = opts.use_takx ? ".takx" : ".tak";

        std::vector<FolderEntry> entries;
        auto const iter_opts = std::filesystem::directory_options::skip_permission_denied;
        std::filesystem::recursive_directory_iterator it(in_root, iter_opts, ec);
        if (ec) {
            std::cerr << "Error: failed to scan input folder '" << opts.input_dir << "': " << ec.message() << "\n";
            return 1;
        }

        for (std::filesystem::recursive_directory_iterator const end; it != end; it.increment(ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            std::filesystem::path const cur = it->path();
            std::string const cur_name = utf8_from_path(cur.filename());
            if (it->is_directory(ec)) {
                if (ec) {
                    ec.clear();
                    continue;
                }
                if (out_nested_in_in) {
                    std::error_code cec;
                    std::filesystem::path const cur_canon = std::filesystem::weakly_canonical(cur, cec);
                    if (!cec && cur_canon == out_base) {
                        it.disable_recursion_pending();
                    }
                }
                continue;
            }
            if (!it->is_regular_file(ec) || ec) {
                ec.clear();
                continue;
            }
            if (is_temp_artifact_name(cur_name)) continue;

            std::string const cur_utf8 = utf8_from_path(cur);
            takio::AudioFormat const fmt = opts.topts.in_format_hint.empty()
                                               ? takio::detect_format_from_path(cur_utf8)
                                               : takio::parse_format_name(opts.topts.in_format_hint);
            if (!is_supported_folder_input(fmt, opts.use_takx, opts.topts.raw_spec)) continue;

            std::filesystem::path const rel = cur.lexically_relative(in_root);
            std::filesystem::path dest_rel = rel;
            dest_rel.replace_extension(path_from_utf8(out_ext));
            std::filesystem::path const dest_fs = out_root / dest_rel;

            FolderEntry entry;
            entry.src_fs = cur;
            entry.src_utf8 = cur_utf8;
            entry.rel_utf8 = utf8_from_path(rel);
            entry.dest_fs = dest_fs;
            entry.dest_utf8 = utf8_from_path(dest_fs);
            entry.dest_key = normalize_collision_key(dest_fs);
            entry.in_fmt = fmt;
            std::error_code sz_ec;
            uintmax_t const sz = std::filesystem::file_size(cur, sz_ec);
            entry.src_size = sz_ec ? 0u : static_cast<uint64_t>(sz);
            entries.push_back(std::move(entry));
        }

        std::sort(entries.begin(), entries.end(),
                  [](const FolderEntry &a, const FolderEntry &b) { return a.rel_utf8 < b.rel_utf8; });

        // Detect destination path collisions (e.g. track.wav + track.flac -> track.takx).
        std::unordered_map<std::string, size_t> dest_counts;
        dest_counts.reserve(entries.size());
        for (const auto &e : entries) {
            ++dest_counts[e.dest_key];
        }

        InterruptGuard const sig_guard;
        size_t converted = 0;
        size_t skipped = 0;
        uint64_t bytes_before = 0;
        uint64_t bytes_after = 0;
        std::vector<FolderFailure> failures;
        bool interrupted = false;

        if (!opts.quiet) {
            std::cout << (opts.use_takx ? "TAK-X Audio Codec " TAKX_VERSION_STRING "\n\n"
                                        : "TAK Audio Compressor/Decompressor 2.3.3\n\n")
                      << "Folder encode: " << opts.input_dir << " -> " << out_dir_utf8 << " (" << entries.size()
                      << " file(s))\n";
        }

        for (const auto &e : entries) {
            if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                interrupted = true;
                break;
            }

            if (dest_counts[e.dest_key] > 1u) {
                std::string const msg = "destination path collision for '" + e.dest_utf8 + "'";
                std::cerr << "Error [" << e.rel_utf8 << "]: " << msg << "\n";
                failures.push_back({e.rel_utf8, msg});
                continue;
            }

            // Incremental skip: destination exists, non-empty, valid header/footer, and mtime >= source mtime.
            std::error_code st_ec;
            bool const dest_exists =
                std::filesystem::exists(e.dest_fs, st_ec) && std::filesystem::is_regular_file(e.dest_fs, st_ec);
            if (!st_ec && dest_exists) {
                std::error_code mt_ec1;
                std::error_code mt_ec2;
                auto const src_mtime = std::filesystem::last_write_time(e.src_fs, mt_ec1);
                auto const dst_mtime = std::filesystem::last_write_time(e.dest_fs, mt_ec2);
                if (!mt_ec1 && !mt_ec2 && dst_mtime >= src_mtime && is_valid_existing_tak(e.dest_utf8, opts.use_takx)) {
                    std::error_code dsz_ec;
                    uintmax_t const dsz = std::filesystem::file_size(e.dest_fs, dsz_ec);
                    bytes_before += e.src_size;
                    bytes_after += dsz_ec ? 0u : static_cast<uint64_t>(dsz);
                    ++skipped;
                    continue;
                }
            }

            std::error_code mk_ec;
            std::filesystem::path const dest_parent = e.dest_fs.parent_path();
            if (!dest_parent.empty()) {
                std::filesystem::create_directories(dest_parent, mk_ec);
                if (mk_ec) {
                    std::string const msg = "cannot create output directory: " + mk_ec.message();
                    std::cerr << "Error [" << e.rel_utf8 << "]: " << msg << "\n";
                    failures.push_back({e.rel_utf8, msg});
                    continue;
                }
            }

            std::string const tmp_dest = make_sibling_temp_path(e.dest_utf8);
            PartialOutputFile tmp_guard;
            tmp_guard.track(tmp_dest);

            try {
                takenc::EncoderConfig eff_cfg = opts.cfg;
                eff_cfg.overwrite = true;
                eff_cfg.verify = false; // We decode-verify tmp_dest explicitly before atomic rename.

                std::string eff_in_wav = e.src_utf8;
                takio::TempWavGuard temp_in;
                bool is_orig_wav = false;

                if (e.in_fmt == takio::AudioFormat::Tak && opts.use_takx) {
                    temp_in.path = takio::make_unique_temp_path("_fxtak.wav");
                    is_orig_wav = tak_file_has_wave_meta(e.src_utf8);
                    if (opts.topts.copy_tags) {
                        merge_extracted_tags(eff_cfg.ape_tags, extract_tak_ape_tags(e.src_utf8));
                    }
                    if (do_decode(e.src_utf8, temp_in.path, false, true, true, false, {}, false, {}, eff_cfg.threads) !=
                        0) {
                        throw std::runtime_error("failed to decode source .tak stream");
                    }
                    if (!is_orig_wav && !eff_cfg.require_exact_file) eff_cfg.wave_metadata_mode = 0;
                    eff_in_wav = temp_in.path;
                } else if (e.in_fmt == takio::AudioFormat::Takx && !opts.use_takx) {
                    temp_in.path = takio::make_unique_temp_path("_fxtak.wav");
                    takx::TakxStreamInfo const xinfo = takx::TakxCodec::inspect_file(e.src_utf8);
                    is_orig_wav = xinfo.exact_file_reconstructible;
                    if (opts.topts.copy_tags) {
                        merge_extracted_tags(eff_cfg.ape_tags, xinfo.tags);
                    }
                    if (do_takx_decode(e.src_utf8, temp_in.path, false, true, false, {}, false, eff_cfg.threads, {}) !=
                        0) {
                        throw std::runtime_error("failed to decode source .takx stream");
                    }
                    if (!is_orig_wav && !eff_cfg.require_exact_file) eff_cfg.wave_metadata_mode = 0;
                    eff_in_wav = temp_in.path;
                } else {
                    bool const direct_wav = opts.topts.in_format_hint.empty() && !opts.topts.raw_spec.valid &&
                                            opts.topts.target_pcm_bits == 0 &&
                                            takio::is_standard_uncompressed_wav_file(e.src_utf8);
                    if (!direct_wav) {
                        if (eff_cfg.require_exact_file) {
                            throw std::runtime_error(
                                "--strict-archival requires an uncompressed RIFF/RF64 WAV source file");
                        }
                        std::map<std::string, std::string> ext_tags;
                        takio::decode_foreign_to_wav(e.src_utf8, opts.topts, temp_in, eff_in_wav, is_orig_wav,
                                                     ext_tags);
                        if (!is_orig_wav) eff_cfg.wave_metadata_mode = 0;
                        if (opts.topts.copy_tags) merge_extracted_tags(eff_cfg.ape_tags, ext_tags);
                    }
                }

                if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                    interrupted = true;
                    break;
                }

                int enc_rc = 0;
                if (opts.use_takx) {
                    enc_rc = do_takx_encode(eff_in_wav, tmp_dest, eff_cfg, opts.takx_no_pitch, opts.takx_no_sparse,
                                            opts.takx_no_nlms, opts.takx_no_adaptive, true);
                } else {
                    enc_rc = do_encode(eff_in_wav, tmp_dest, eff_cfg, true);
                }
                if (enc_rc != 0) {
                    throw std::runtime_error("encode failed");
                }

                // Verify the temporary output by decoding it before placing it under its final name.
                if (opts.use_takx) {
                    takx::TakxDecodeOptions vopts;
                    vopts.verify_only = true;
                    vopts.verify_md5 = true;
                    vopts.threads = eff_cfg.threads;
                    vopts.ignore_correction = true;
                    takx::TakxCodec::decode_file(tmp_dest, {}, vopts);
                } else {
                    if (verify_encoded(eff_in_wav, tmp_dest, eff_cfg.ignore_header_size, true, true, true, {}) != 0) {
                        throw std::runtime_error("post-encode decode verification failed");
                    }
                }

                if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                    interrupted = true;
                    break;
                }

                std::error_code dsz_ec;
                uintmax_t const out_sz = std::filesystem::file_size(path_from_utf8(tmp_dest), dsz_ec);
                if (dsz_ec || out_sz == 0u) {
                    throw std::runtime_error("encoded output file is empty");
                }

                atomic_replace_file(tmp_dest, e.dest_utf8);
                tmp_guard.keep();

                bytes_before += e.src_size;
                bytes_after += static_cast<uint64_t>(out_sz);
                ++converted;

                if (!opts.quiet) {
                    std::cout << "  [OK] " << e.rel_utf8 << " (" << e.src_size << " -> " << out_sz << " B, "
                              << format_percent_ratio(static_cast<uint64_t>(out_sz), e.src_size) << ")\n";
                }
            } catch (const std::exception &ex) {
                std::cerr << "Error [" << e.rel_utf8 << "]: " << ex.what() << "\n";
                failures.push_back({e.rel_utf8, ex.what()});
            }
        }

        if (interrupted) {
            std::cerr << "Interrupted: stopped before completing remaining files.\n";
        }

        size_t const total = entries.size();
        std::cout << "Files: " << total << " total (" << converted << " converted, " << skipped << " skipped, "
                  << failures.size() << " failed)\n"
                  << "Bytes: " << bytes_before << " before -> " << bytes_after << " after ("
                  << format_percent_ratio(bytes_after, bytes_before) << ")\n"
                  << "Failures: " << failures.size() << "\n";

        return (failures.empty() && !interrupted) ? 0 : 1;
    }

} // namespace takc_cli
