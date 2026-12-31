// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 mkduncan
#include "tak_encoder/ape_tag.hpp"
#include "tak_encoder/md5.hpp"
#include "takc_cli.hpp"

#include "takx/takx.h"
#include "takx/worker_pool.hpp"

#include <atomic>
#include <csignal>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <tuple>
#include <unordered_map>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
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

        // For tests. TAKC_TEST_STOP=kill:7 ends the program at the seventh of these points, as a crash would there, and
        // interrupt:7 acts like Ctrl+C there; a name instead of the number means the first point of that name.
        // wait:<point>:<path> creates <path>.reached there and waits until <path> exists.
        void test_point(const char *name) {
            static std::string const spec = []() {
#ifdef _WIN32
                char *buf = nullptr;
                size_t len = 0;
                std::string text = (_dupenv_s(&buf, &len, "TAKC_TEST_STOP") == 0 && buf != nullptr) ? buf : "";
                std::free(buf);
                return text;
#else
                const char *text = std::getenv("TAKC_TEST_STOP");
                return std::string(text != nullptr ? text : "");
#endif
            }();
            static size_t count = 0;
            static bool done = false;
            if (spec.empty() || done) return;
            ++count;
            size_t const colon = std::min(spec.find(':'), spec.size() - 1u);
            size_t const end = std::min(spec.find(':', colon + 1u), spec.size());
            std::string const where = spec.substr(colon + 1u, end - colon - 1u);
            if (where != name && where != std::to_string(count)) return;
            done = true;
            if (spec.starts_with("kill:")) std::_Exit(99);
            if (spec.starts_with("interrupt:")) handle_folder_signal(0);
            if (spec.starts_with("wait:") && end < spec.size()) {
                std::string const path = spec.substr(end + 1u);
                std::ofstream(path_from_utf8(path + ".reached")).close();
                std::error_code ec;
                while (!std::filesystem::exists(path_from_utf8(path), ec)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            }
        }

        // Whether someone can answer a question.
        bool stdin_is_terminal() noexcept {
#ifdef _WIN32
            DWORD mode = 0; // _isatty() is true for the null device too
            return GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode) != 0;
#else
            return isatty(STDIN_FILENO) != 0;
#endif
        }

        std::string truncate_utf8_tail(const std::string &utf8, size_t max_codepoints, size_t &est_cols_out) {
            std::vector<size_t> starts;
            starts.reserve(utf8.size() + 1u);
            for (size_t i = 0; i < utf8.size();) {
                starts.push_back(i);
                unsigned char const c = static_cast<unsigned char>(utf8[i]);
                size_t len = 1u;
                if ((c & 0xE0u) == 0xC0u) {
                    len = 2u;
                } else if ((c & 0xF0u) == 0xE0u) {
                    len = 3u;
                } else if ((c & 0xF8u) == 0xF0u) {
                    len = 4u;
                }
                i = (i + len <= utf8.size()) ? (i + len) : utf8.size();
            }
            size_t const n_cp = starts.size();
            std::string out;
            if (n_cp <= max_codepoints) {
                out = utf8;
            } else {
                size_t const keep = (max_codepoints > 3u) ? (max_codepoints - 3u) : max_codepoints;
                size_t const start_byte = starts[n_cp - keep];
                out = (max_codepoints > 3u) ? ("..." + utf8.substr(start_byte)) : utf8.substr(start_byte);
            }
            size_t cols = 0u;
            for (size_t i = 0; i < out.size();) {
                unsigned char const c = static_cast<unsigned char>(out[i]);
                if (c < 0x80u) {
                    ++cols;
                    ++i;
                } else {
                    size_t len = 1u;
                    if ((c & 0xE0u) == 0xC0u) {
                        len = 2u;
                    } else if ((c & 0xF0u) == 0xE0u) {
                        len = 3u;
                    } else if ((c & 0xF8u) == 0xF0u) {
                        len = 4u;
                    }
                    cols += 2u;
                    i = (i + len <= out.size()) ? (i + len) : out.size();
                }
            }
            est_cols_out = cols;
            return out;
        }

        class FolderProgressReporter {
          public:
            FolderProgressReporter(const char *mode, size_t total, bool enabled)
                : mode_(mode), total_(total), enabled_(enabled), start_(std::chrono::steady_clock::now()) {
                if (!enabled_) return;
                {
                    std::lock_guard<std::mutex> const lk(mu_);
                    emit_locked();
                }
                ticker_ = std::thread([this]() { ticker_loop(); });
            }

            ~FolderProgressReporter() { finish(done_, failed_); }

            FolderProgressReporter(const FolderProgressReporter &) = delete;
            FolderProgressReporter &operator=(const FolderProgressReporter &) = delete;
            FolderProgressReporter(FolderProgressReporter &&) = delete;
            FolderProgressReporter &operator=(FolderProgressReporter &&) = delete;

            void set_current(const std::string &rel_utf8) {
                if (!enabled_) return;
                std::lock_guard<std::mutex> const lk(mu_);
                if (finished_) return;
                current_ = rel_utf8;
                auto const now = std::chrono::steady_clock::now();
                if (!emitted_ || now - last_emit_ >= std::chrono::milliseconds(200)) {
                    emit_locked();
                }
            }

            [[nodiscard]] bool enabled() const { return enabled_; }

            // The time left is estimated from the work: the bytes of the files to convert or check, without those
            // that are skipped. What is known of it changes with each decision about a file.
            void change_work(uint64_t before, uint64_t after) {
                std::lock_guard<std::mutex> const lk(mu_);
                work_ = work_ - before + after;
            }

            // A file with `work` bytes is at `share`. Called from any thread. `file` only tells files apart.
            void tell_share(const void *file, uint64_t work, double share) {
                if (!enabled_) return;
                std::lock_guard<std::mutex> const lk(mu_);
                if (!work_start_) work_start_ = std::chrono::steady_clock::now();
                running_[file] = static_cast<double>(work) * std::clamp(share, 0.0, 1.0);
            }

            void finish_work(const void *file, uint64_t work) {
                if (!enabled_) return;
                std::lock_guard<std::mutex> const lk(mu_);
                running_.erase(file);
                work_done_ += work;
            }

            void advance(size_t done, size_t failed) {
                if (!enabled_) return;
                std::lock_guard<std::mutex> const lk(mu_);
                if (finished_) return;
                done_ = done;
                failed_ = failed;
                auto const now = std::chrono::steady_clock::now();
                if (!emitted_ || now - last_emit_ >= std::chrono::milliseconds(200)) {
                    emit_locked();
                }
            }

            void report_error(const std::string &line) {
                if (!enabled_) {
                    std::cerr << line << "\n";
                    std::cerr.flush();
                    return;
                }
                std::lock_guard<std::mutex> const lk(mu_);
                clear_locked();
                std::cerr << line << "\n";
                std::cerr.flush();
                if (!finished_) {
                    emit_locked();
                }
            }

            void report_output(const std::string &line) {
                if (!enabled_) {
                    std::cout << line << "\n";
                    std::cout.flush();
                    return;
                }
                std::lock_guard<std::mutex> const lk(mu_);
                clear_locked();
                std::cout << line << "\n";
                std::cout.flush();
                if (!finished_) {
                    emit_locked();
                }
            }

            bool prompt_overwrite(const std::string &dest_utf8, const std::string &what_it_is) {
                std::lock_guard<std::mutex> const lk(mu_);
                if (enabled_) {
                    clear_locked();
                }
                std::cout << "File '" << dest_utf8 << "' " << what_it_is << ". Overwrite? (y/n): ";
                std::cout.flush();
                std::string ans;
                bool const accepted = static_cast<bool>(std::getline(std::cin, ans)) && (ans == "y" || ans == "Y");
                if (accepted && enabled_ && !finished_) {
                    emit_locked();
                }
                return accepted;
            }

            void finish(size_t done, size_t failed) {
                if (!enabled_) return;
                bool need_join = false;
                {
                    std::lock_guard<std::mutex> const lk(mu_);
                    if (!finished_) {
                        done_ = done;
                        failed_ = failed;
                        if (!emitted_ || done_ != last_done_) {
                            emit_locked();
                        }
                        clear_locked();
                        finished_ = true;
                        stop_ = true;
                        need_join = true;
                    }
                }
                if (need_join) {
                    cv_.notify_all();
                    if (ticker_.joinable()) {
                        ticker_.join();
                    }
                }
            }

          private:
            void ticker_loop() {
                std::unique_lock<std::mutex> lk(mu_);
                while (!stop_) {
                    cv_.wait_for(lk, std::chrono::milliseconds(250), [this]() { return stop_; });
                    if (stop_ || finished_) break;
                    emit_locked();
                }
            }

            void emit_locked() {
                auto const now = std::chrono::steady_clock::now();
                long long const elapsed_s = std::chrono::duration_cast<std::chrono::seconds>(now - start_).count();
                double share = total_ > 0u ? static_cast<double>(done_) / static_cast<double>(total_) : 1.0;
                char left[32]{};
                if (work_ > 0u) {
                    double work_done = static_cast<double>(work_done_);
                    for (const auto &[file, bytes] : running_) work_done += bytes;
                    share = std::min(work_done / static_cast<double>(work_), 1.0);
                    double const worked_s =
                        work_start_ ? std::chrono::duration<double>(now - *work_start_).count() : 0.0;
                    if (worked_s >= 1.0 && share > 0.0) {
                        auto const left_s = static_cast<long long>(std::llround(worked_s / share - worked_s));
                        std::snprintf(left, sizeof(left), ", %lld:%02lld left", left_s / 60, left_s % 60);
                    }
                }
                int const pct = static_cast<int>(share * 100.0);
                char fails[32]{};
                if (failed_ > 0u) std::snprintf(fails, sizeof(fails), " %zu fail", failed_);
                char prefix[160]{};
                int prefix_len = std::snprintf(prefix, sizeof(prefix), "[%s %zu/%zu %3d%% %llds%s%s] ", mode_, done_,
                                               total_, pct, elapsed_s, left, fails);
                if (prefix_len < 0) prefix_len = 0;
                size_t const max_cols = 78u;
                size_t const pcols = static_cast<size_t>(prefix_len);
                size_t max_tail_cp = 24u;
                if (pcols >= max_cols) {
                    max_tail_cp = 0u;
                } else {
                    size_t const avail_cols = max_cols - pcols;
                    if (avail_cols < max_tail_cp * 2u) {
                        max_tail_cp = std::min<size_t>(max_tail_cp, avail_cols / 2u);
                    }
                }
                size_t tail_cols = 0u;
                std::string tail;
                if (max_tail_cp > 0u && !current_.empty()) {
                    tail = truncate_utf8_tail(current_, max_tail_cp, tail_cols);
                }
                size_t const total_cols = pcols + tail_cols;
                std::cout << '\r' << prefix << tail;
                if (last_width_ > total_cols) {
                    std::cout << std::string(last_width_ - total_cols, ' ');
                }
                std::cout.flush();
                last_width_ = total_cols;
                last_done_ = done_;
                last_emit_ = now;
                emitted_ = true;
            }

            void clear_locked() {
                if (last_width_ == 0u) return;
                std::cout << '\r' << std::string(last_width_, ' ') << '\r';
                std::cout.flush();
                last_width_ = 0u;
            }

            const char *mode_ = "";
            size_t total_ = 0u;
            bool enabled_ = false;
            std::chrono::steady_clock::time_point start_;

            std::mutex mu_;
            std::condition_variable cv_;
            std::thread ticker_;
            bool stop_ = false;
            bool finished_ = false;
            bool emitted_ = false;
            size_t done_ = 0u;
            size_t last_done_ = 0u;
            size_t failed_ = 0u;
            size_t last_width_ = 0u;
            std::string current_;
            std::chrono::steady_clock::time_point last_emit_;
            uint64_t work_ = 0u;
            uint64_t work_done_ = 0u;
            std::map<const void *, double> running_; // how many bytes of these files are done
            std::optional<std::chrono::steady_clock::time_point> work_start_;
        };

        // The work on one file by a run that takes one after another.
        class FileWork {
          public:
            FileWork(FolderProgressReporter &progress, uint64_t work) : progress_(progress), work_(work) { tell(0.0); }
            ~FileWork() { progress_.finish_work(this, work_); }
            FileWork(const FileWork &) = delete;
            FileWork &operator=(const FileWork &) = delete;
            void tell(double share) { progress_.tell_share(this, work_, share); }

          private:
            FolderProgressReporter &progress_;
            uint64_t work_;
        };

        bool is_temp_artifact_name(const std::string &filename) {
            return filename == ".takc_state.tsv" || filename.find(".takc_tmp_") != std::string::npos ||
                   filename.find(".takx_tmp_") != std::string::npos;
        }

        struct SourceState {
            uint64_t src_size = 0;
            long long src_mtime_ticks = 0;
            uint64_t dst_size = 0;
            std::string cfg_hash;
            std::string sidecar_sig;
            std::string src_rel_key; // source path below the input folder
            std::string root_id;     // hash of the input folder's absolute path
            std::string sample_hash; // see sample_source_hash()
            // Tell whether the output is still as takc wrote it. The time is recorded only for .flac and .wav outputs,
            // which people edit; 0 for others.
            long long dst_mtime_ticks = 0;
            std::string dst_hash; // see whole_file_hash()
            // Empty when takc 2.14.0 or older recorded the output.
            std::string dst_name; // path below the output folder, with '/', spelled as on the disk
            std::string src_name; // the same below the input folder
            std::string src_hash; // see source_hash()
        };

        // MD5 over up to sixteen 64 KiB pieces spread evenly over the file (all of a file of at
        // most 1 MiB). It tells a moved input folder from another folder whose files have the same
        // names, sizes, and times, and is read only then. Not for deciding whether a file was edited, because an edit
        // between two pieces changes nothing here. Empty when the file cannot be read.
        std::string sample_source_hash(const std::filesystem::path &path, uint64_t size) {
            constexpr uint64_t kPiece = 64u << 10;
            constexpr uint64_t kPieces = 16u;
            std::ifstream ifs(path, std::ios::binary);
            if (!ifs) return {};
            takenc::MD5 md5;
            std::vector<char> buf(static_cast<size_t>(kPiece));
            uint64_t const last = (size > kPiece) ? size - kPiece : 0u;
            for (uint64_t i = 0; i < kPieces; ++i) {
                uint64_t const off = (size <= kPiece * kPieces) ? i * kPiece : (last / (kPieces - 1u)) * i;
                if (off >= size) break;
                size_t const want = static_cast<size_t>(std::min(kPiece, size - off));
                ifs.seekg(static_cast<std::streamoff>(off));
                ifs.read(buf.data(), static_cast<std::streamsize>(want));
                if (ifs.gcount() != static_cast<std::streamsize>(want)) return {};
                md5.update(reinterpret_cast<const uint8_t *>(buf.data()), want);
            }
            md5.finalize();
            return md5.to_string();
        }

        // MD5 of a whole file. Of an output, it is taken when the file is written, and again before it is moved or
        // deleted, or when the time of a .flac or .wav output is no longer the recorded one: it tells a copied file
        // from an edited one, wherever the edit is. Of a source and its correction file, it tells a moved file from
        // another one. Empty when a file cannot be read, or when the run is interrupted.
        // `reading` and `stop` are for several files at once (HashesAhead).
        std::string whole_file_hash(const std::filesystem::path &path, const std::filesystem::path &correction = {},
                                    std::mutex *reading = nullptr, const std::atomic<bool> *stop = nullptr) {
            takenc::MD5 md5;
            std::vector<char> buf(reading != nullptr ? 8u << 20 : 1u << 20);
            for (const auto *file : {&path, &correction}) {
                if (file->empty()) continue;
                std::ifstream ifs(*file, std::ios::binary);
                if (!ifs) return {};
                while (ifs) {
                    if (g_folder_interrupted.load(std::memory_order_relaxed)) return {};
                    if (stop != nullptr && stop->load(std::memory_order_relaxed)) return {};
                    {
                        std::unique_lock<std::mutex> lock;
                        if (reading != nullptr) lock = std::unique_lock(*reading);
                        ifs.read(buf.data(), static_cast<std::streamsize>(buf.size()));
                    }
                    md5.update(reinterpret_cast<const uint8_t *>(buf.data()), static_cast<size_t>(ifs.gcount()));
                }
                if (!ifs.eof()) return {};
            }
            md5.finalize();
            return md5.to_string();
        }

        std::string compute_folder_config_fingerprint(const FolderConvertOptions &opts) {
            takenc::MD5 md5;
            auto add_bytes = [&md5](const void *data, size_t n) {
                if (n > 0u) md5.update(static_cast<const uint8_t *>(data), n);
            };
            auto add_u8 = [&add_bytes](uint8_t v) { add_bytes(&v, 1u); };
            auto add_bool = [&add_u8](bool v) { add_u8(v ? 1u : 0u); };
            auto add_i32 = [&add_bytes](int v) {
                int32_t const w = static_cast<int32_t>(v);
                add_bytes(&w, sizeof(w));
            };
            auto add_u64 = [&add_bytes](uint64_t v) { add_bytes(&v, sizeof(v)); };
            auto add_f64 = [&add_u64](double v) {
                uint64_t bits = 0u;
                std::memcpy(&bits, &v, sizeof(bits));
                add_u64(bits);
            };
            auto add_str = [&add_u64, &add_bytes](const std::string &s) {
                add_u64(static_cast<uint64_t>(s.size()));
                add_bytes(s.data(), s.size());
            };

            add_bool(opts.use_takx);
            add_bool(opts.takx_no_pitch);
            add_bool(opts.takx_no_sparse);
            add_bool(opts.takx_no_nlms);
            add_bool(opts.takx_no_adaptive);
            add_bool(opts.no_correction);
            add_bool(opts.require_correction);
            // Added only for this direction, so that libraries converted by 2.13.0 stay up to date.
            if (opts.decode_to != takio::AudioFormat::Unknown) add_i32(static_cast<int>(opts.decode_to));

            const auto &c = opts.cfg;
            add_i32(c.max_lpc_mode);
            add_i32(c.max_filter_order_idx);
            add_bool(c.test_filters);
            add_bool(c.max_compression);
            add_bool(c.test_subframe_splits);
            add_i32(c.max_frame_lpc_mode);
            add_i32(c.preset);
            add_i32(c.eval_level);
            add_i32(c.refinement_passes);
            add_i32(c.refinement_taps);
            add_bool(c.try_burg);
            add_bool(c.try_tukey);
            add_bool(c.try_size7);
            add_bool(c.try_mc_decorr);
            add_bool(c.fast_split_screen);
            add_bool(c.deep_polish);
            add_i32(c.exact_frame_candidates);
            add_bool(c.write_ape_tag);
            add_u64(static_cast<uint64_t>(c.ape_tags.size()));
            for (const auto &[k, v] : c.ape_tags) {
                add_str(k);
                add_str(v);
            }
            add_i32(c.lossy_quality);
            add_bool(c.write_correction);
            add_bool(c.exact_entropy_search);
            add_f64(c.decode_complexity_lambda);
            add_i32(c.max_decode_taps);
            add_bool(c.write_seek_table);
            add_i32(c.seek_interval_frames);
            add_bool(c.require_exact_file);
            add_i32(c.frame_size_limit);
            add_i32(c.wave_metadata_mode);
            add_bool(c.write_md5);
            add_bool(c.ignore_header_size);

            const auto &t = opts.topts;
            add_i32(t.target_pcm_bits);
            add_bool(t.copy_tags);
            add_u8(static_cast<uint8_t>(t.backend));
            add_bool(t.raw_spec.valid);
            add_i32(static_cast<int>(t.raw_spec.sample_rate));
            add_i32(static_cast<int>(t.raw_spec.channels));
            add_i32(static_cast<int>(t.raw_spec.bits_per_sample));
            add_bool(t.raw_spec.is_float);
            add_bool(t.raw_spec.is_unsigned);
            add_bool(t.raw_spec.big_endian);
            add_bool(t.raw_spec.is_ulaw);
            add_bool(t.raw_spec.is_alaw);

            md5.finalize();
            return md5.to_string();
        }

        std::string hex_encode_utf8(const std::string &s) {
            static constexpr char kHex[] = "0123456789abcdef";
            std::string out;
            out.reserve(s.size() * 2u);
            for (unsigned char const c : s) {
                out.push_back(kHex[c >> 4]);
                out.push_back(kHex[c & 0x0Fu]);
            }
            return out;
        }

        bool hex_decode_utf8(const std::string &h, std::string &out) {
            if ((h.size() & 1u) != 0u) return false;
            auto nib = [](char c) noexcept -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            out.clear();
            out.reserve(h.size() / 2u);
            for (size_t i = 0; i < h.size(); i += 2u) {
                int const hi = nib(h[i]);
                int const lo = nib(h[i + 1u]);
                if (hi < 0 || lo < 0) return false;
                out.push_back(static_cast<char>((hi << 4) | lo));
            }
            return true;
        }

        std::string state_header_line() {
            using Period = std::filesystem::file_time_type::period;
            return "TAKC_FOLDER_STATE 5 " + std::to_string(Period::num) + " " + std::to_string(Period::den);
        }

        // The record is a log: a later line about an output replaces an earlier one. This line says that the output is
        // there. takc 2.13.0 and later read it.
        std::string state_entry_line(const std::string &key, const SourceState &st) {
            return hex_encode_utf8(key) + '\t' + std::to_string(st.src_size) + '\t' +
                   std::to_string(st.src_mtime_ticks) + '\t' + std::to_string(st.dst_size) + '\t' + st.cfg_hash + '\t' +
                   st.sidecar_sig + '\t' + hex_encode_utf8(st.src_rel_key) + '\t' + st.root_id + '\t' + st.sample_hash +
                   (st.dst_mtime_ticks == 0 ? std::string()
                                            : '\t' + std::to_string(st.dst_mtime_ticks) + '\t' + st.dst_hash) +
                   '\n';
        }

        // This line comes before that one, and before the output gets its name: after an interruption between the two,
        // the file is recognised by its content. takc 2.14.0 and older skip it. Empty when the content is not known.
        std::string state_content_line(const SourceState &st) {
            if (st.src_hash.empty() || st.dst_hash.empty()) return {};
            return hex_encode_utf8(st.dst_name) + '\t' + hex_encode_utf8(st.src_name) + '\t' +
                   std::to_string(st.src_size) + '\t' + std::to_string(st.src_mtime_ticks) + '\t' +
                   std::to_string(st.dst_size) + '\t' + st.cfg_hash + '\t' + st.sidecar_sig + '\t' + st.root_id + '\t' +
                   st.sample_hash + '\t' + std::to_string(st.dst_mtime_ticks) + '\t' + st.dst_hash + '\t' +
                   st.src_hash + '\n';
        }

        // The output is no longer there. takc 2.14.0 and older skip this line too.
        std::string state_removal_line(const std::string &key) {
            return hex_encode_utf8(key) + "\tremoved\n";
        }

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

        std::string recorded_name(const std::filesystem::path &relative) {
            std::string s = utf8_from_path(relative);
#ifdef _WIN32
            std::replace(s.begin(), s.end(), '\\', '/');
#endif
            return s;
        }

        // Whether a recorded name is one below a folder.
        bool is_inner_name(const std::string &name) {
            std::filesystem::path const p = path_from_utf8(name);
            return !p.empty() && !p.has_root_path() && p.has_filename() && p == p.lexically_normal() &&
                   *p.begin() != "..";
        }

        struct FolderRecord {
            std::unordered_map<std::string, SourceState> outputs; // by the key of the output below the output folder
            std::unordered_map<std::string, SourceState> begun;   // with a content line only
            bool interrupted = false;                             // it has lines that only an interrupted run leaves
            bool usable = false;  // there is a record, and it starts with the header that takc writes
            bool damaged = false; // there is one, and something in it cannot be read
        };

        bool parse_state_line(const std::string &line, FolderRecord &record) {
            std::vector<std::string> f;
            for (size_t start = 0u;;) {
                size_t const tab = line.find('\t', start);
                f.push_back(line.substr(start, tab - start));
                if (tab == std::string::npos) break;
                start = tab + 1u;
            }
            std::string key;
            SourceState st;
            if (f.size() == 2u) {
                if (f[1] != "removed" || !hex_decode_utf8(f[0], key)) return false;
                record.outputs.erase(key);
                record.begun.erase(key);
                record.interrupted = true;
                return true;
            }
            try {
                if (f.size() == 12u) {
                    if (!hex_decode_utf8(f[0], st.dst_name) || !hex_decode_utf8(f[1], st.src_name) ||
                        !is_inner_name(st.dst_name) || !is_inner_name(st.src_name) || f[10].size() != 32u ||
                        f[11].size() != 32u) {
                        return false;
                    }
                    st.src_size = std::stoull(f[2]);
                    st.src_mtime_ticks = std::stoll(f[3]);
                    st.dst_size = std::stoull(f[4]);
                    st.cfg_hash = f[5];
                    st.sidecar_sig = f[6];
                    st.root_id = f[7];
                    st.sample_hash = f[8];
                    st.dst_mtime_ticks = std::stoll(f[9]);
                    st.dst_hash = f[10];
                    st.src_hash = f[11];
                    st.src_rel_key = normalize_collision_key(path_from_utf8(st.src_name));
                    key = normalize_collision_key(path_from_utf8(st.dst_name));
                    record.begun[std::move(key)] = std::move(st);
                    return true;
                }
                if ((f.size() != 9u && f.size() != 11u) || !hex_decode_utf8(f[0], key) ||
                    !hex_decode_utf8(f[6], st.src_rel_key)) {
                    return false;
                }
                st.src_size = std::stoull(f[1]);
                st.src_mtime_ticks = std::stoll(f[2]);
                st.dst_size = std::stoull(f[3]);
                if (f.size() == 11u) st.dst_mtime_ticks = std::stoll(f[9]);
            } catch (const std::exception &) {
                return false;
            }
            st.cfg_hash = f[4];
            st.sidecar_sig = f[5];
            st.root_id = f[7];
            st.sample_hash = f[8];
            if (f.size() == 11u) st.dst_hash = f[10];
            if (st.cfg_hash.empty() || st.sidecar_sig.empty() || st.src_rel_key.empty() || st.root_id.empty() ||
                st.sample_hash.empty()) {
                return false;
            }
            // The content line in front of this one is about the same file, unless takc 2.14.0 or older wrote this one.
            if (auto const content = record.begun.find(key); content != record.begun.end()) {
                if (state_entry_line(key, content->second) == line + '\n') st = std::move(content->second);
                record.begun.erase(content);
            }
            record.outputs[std::move(key)] = std::move(st);
            return true;
        }

        FolderRecord load_folder_record(const std::filesystem::path &path) {
            FolderRecord record;
            std::error_code ec;
            if (std::filesystem::symlink_status(path, ec).type() == std::filesystem::file_type::not_found)
                return record;
            std::ifstream ifs(path, std::ios::binary);
            std::string line;
            record.damaged = true;
            if (!ifs || !std::getline(ifs, line)) return record;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line != state_header_line()) return record;
            record.usable = true;
            record.damaged = ifs.eof(); // takc ends every line with a line break
            while (std::getline(ifs, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (ifs.eof() || (!line.empty() && !parse_state_line(line, record))) record.damaged = true;
            }
            if (ifs.bad()) record.damaged = true;
            record.interrupted = record.interrupted || !record.begun.empty();
            return record;
        }

        bool append_to_folder_record(const std::filesystem::path &path, bool &header_written,
                                     const std::string &lines) {
            std::ios_base::openmode const mode = std::ios::binary | (header_written ? std::ios::app : std::ios::trunc);
            std::ofstream ofs(path, mode);
            if (!ofs) return false;
            if (!header_written) {
                ofs << state_header_line() << '\n';
                header_written = true;
            }
            ofs << lines;
            ofs.flush();
            return static_cast<bool>(ofs);
        }

        void write_folder_record(const std::filesystem::path &path,
                                 const std::unordered_map<std::string, SourceState> &outputs) {
            std::vector<std::string> keys;
            keys.reserve(outputs.size());
            for (const auto &[k, v] : outputs) {
                (void)v;
                keys.push_back(k);
            }
            std::sort(keys.begin(), keys.end());
            std::string const path_utf8 = utf8_from_path(path);
            std::string const tmp_path = make_sibling_temp_path(path_utf8);
            PartialOutputFile tmp_guard;
            tmp_guard.track(tmp_path);
            test_point("rewrite");
            {
                std::ofstream ofs(path_from_utf8(tmp_path), std::ios::binary | std::ios::trunc);
                if (!ofs) return;
                ofs << state_header_line() << '\n';
                for (const auto &k : keys) {
                    const SourceState &st = outputs.at(k);
                    ofs << state_content_line(st) << state_entry_line(k, st);
                }
                ofs.flush();
                if (!ofs) return;
            }
            test_point("rewritten");
            atomic_replace_file(tmp_path, path_utf8);
            tmp_guard.keep();
            test_point("replaced");
        }

        bool is_supported_folder_input(takio::AudioFormat fmt, const FolderConvertOptions &opts) {
            bool const decoding = opts.decode_to != takio::AudioFormat::Unknown;
            switch (fmt) {
            case takio::AudioFormat::Unknown:
                return false;
            case takio::AudioFormat::Tak:
                return decoding || opts.use_takx;
            case takio::AudioFormat::Takx:
                return decoding || !opts.use_takx;
            case takio::AudioFormat::Raw:
                return !decoding && opts.topts.raw_spec.valid;
            default:
                return !decoding;
            }
        }

        // ------------------------------------------------------------------------------------- --copy-others
        // A copied file is recorded as every other output, with these options instead of those of the encoder.
        constexpr std::string_view kCopyOptions = "636f7079206f66206120736f75726365";

        bool is_copy(const SourceState &st) {
            return st.cfg_hash == kCopyOptions;
        }

        bool is_lossy_music(takio::AudioFormat fmt) {
            return fmt == takio::AudioFormat::Mp3 || fmt == takio::AudioFormat::Aac ||
                   fmt == takio::AudioFormat::Vorbis || fmt == takio::AudioFormat::Opus;
        }

        // Covers, cue sheets, logs and playlists.
        bool belongs_to_music(const std::filesystem::path &file) {
            static constexpr std::string_view kExtensions[] = {".jpg",  ".jpeg", ".png", ".gif", ".bmp",
                                                               ".webp", ".cue",  ".log", ".m3u", ".m3u8"};
            std::string ext = utf8_from_path(file.extension());
            for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return std::find(std::begin(kExtensions), std::end(kExtensions), ext) != std::end(kExtensions);
        }

        bool is_path_within(const std::filesystem::path &candidate, const std::filesystem::path &ancestor) {
            std::filesystem::path::const_iterator ci = candidate.begin();
            std::filesystem::path::const_iterator ai = ancestor.begin();
            for (; ai != ancestor.end(); ++ai, ++ci) {
                if (ci == candidate.end() || *ci != *ai) return false;
            }
            return true;
        }

        bool is_valid_existing_output(const std::string &dest_utf8, const FolderConvertOptions &opts) {
            std::filesystem::path const dest_fs = path_from_utf8(dest_utf8);
            std::error_code ec;
            uintmax_t const sz = std::filesystem::file_size(dest_fs, ec);
            if (ec || sz == 0u) return false;
            if (opts.decode_to == takio::AudioFormat::Unknown && opts.use_takx) {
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
            if (ifs.gcount() != 4) return false;
            if (opts.decode_to == takio::AudioFormat::Flac) return std::memcmp(magic, "fLaC", 4) == 0;
            if (opts.decode_to == takio::AudioFormat::Wav) {
                return std::memcmp(magic, "RIFF", 4) == 0 || std::memcmp(magic, "RF64", 4) == 0;
            }
            return std::memcmp(magic, "tBaK", 4) == 0;
        }

        bool read_mtime_ticks(const std::filesystem::path &p, long long &ticks_out) {
            std::error_code ec;
            auto const mtime = std::filesystem::last_write_time(p, ec);
            if (!ec) ticks_out = static_cast<long long>(mtime.time_since_epoch().count());
            return !ec;
        }

        struct FolderEntry {
            std::filesystem::path src_fs;
            std::string src_utf8;
            std::string rel_utf8;
            std::filesystem::path dest_fs;
            std::string dest_utf8;
            std::string dest_key;
            std::string rel_dest_key;
            std::string rel_src_key;
            std::string dst_name; // as in SourceState
            std::string src_name;
            takio::AudioFormat in_fmt = takio::AudioFormat::Unknown;
            bool copy = false; // see FolderConvertOptions::copy_others
            uint64_t src_size = 0;
            uint64_t work = 0; // see FolderProgressReporter::change_work()
            // Set by decide_folder_file(), before the source is read.
            bool have_src_mtime = false;
            long long src_mtime_ticks = 0;
            std::string sidecar_sig;
        };

        struct FolderFailure {
            std::string rel_path;
            std::string reason;
        };

        // Names one file or folder whatever its path is called. Whether two names mean the same file depends on the
        // file system (case, Unicode form), so equal names alone do not find every collision. Empty when unknown.
        std::string file_identity(const std::filesystem::path &p) {
#ifdef _WIN32
            HANDLE const h =
                CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr); // also opens folders
            if (h == INVALID_HANDLE_VALUE) return {};
            BY_HANDLE_FILE_INFORMATION info{};
            bool const ok = GetFileInformationByHandle(h, &info) != 0;
            CloseHandle(h);
            if (!ok) return {};
            return std::to_string(info.dwVolumeSerialNumber) + ":" + std::to_string(info.nFileIndexHigh) + ":" +
                   std::to_string(info.nFileIndexLow);
#else
            struct stat info{};
            if (::stat(p.c_str(), &info) != 0) return {};
            return std::to_string(info.st_dev) + ":" + std::to_string(info.st_ino);
#endif
        }

        std::string input_root_id(const std::filesystem::path &canonical_root) {
            std::string const key = normalize_collision_key(canonical_root);
            takenc::MD5 md5;
            md5.update(reinterpret_cast<const uint8_t *>(key.data()), key.size());
            md5.finalize();
            return md5.to_string();
        }

        std::string format_percent_ratio(uint64_t after, uint64_t before) {
            if (before == 0u) return "0.00%";
            double const pct = 100.0 * static_cast<double>(after) / static_cast<double>(before);
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "%.2f%%", pct);
            return std::string(buf);
        }

        std::string compute_sidecar_sig(const FolderEntry &e, const FolderConvertOptions &opts) {
            // Other sources than .tak and .takx have no correction file.
            if (opts.no_correction || (e.in_fmt != takio::AudioFormat::Takx && e.in_fmt != takio::AudioFormat::Tak)) {
                return "0";
            }

            std::filesystem::path const sidecar_fs = path_from_utf8(e.src_utf8 + "c");
            std::error_code ec;
            bool const ex = std::filesystem::exists(sidecar_fs, ec);
            if (ec) return "err";
            if (!ex) return "none";

            bool const is_file = std::filesystem::is_regular_file(sidecar_fs, ec);
            if (ec) return "err";
            if (!is_file) return "none";

            std::error_code sz_ec;
            uintmax_t const sz = std::filesystem::file_size(sidecar_fs, sz_ec);
            if (sz_ec) return "err";

            std::error_code mt_ec;
            auto const mt = std::filesystem::last_write_time(sidecar_fs, mt_ec);
            if (mt_ec) return "err";

            long long const ticks = static_cast<long long>(mt.time_since_epoch().count());
            return "1:" + std::to_string(static_cast<uint64_t>(sz)) + ":" + std::to_string(ticks);
        }

        // The content of a source together with that of its correction file, if e.sidecar_sig says that it has one.
        std::string source_hash(const FolderEntry &e) {
            return whole_file_hash(e.src_fs, e.sidecar_sig.starts_with("1:") ? path_from_utf8(e.src_utf8 + "c")
                                                                             : std::filesystem::path());
        }

        template <typename VisitFile>
        void scan_directory_tree(const std::filesystem::path &root, const std::filesystem::path *skip_dir_canon,
                                 std::vector<FolderFailure> &scan_failures, VisitFile &&visit_file) {
            auto rel_label = [&root](const std::filesystem::path &p) -> std::string {
                std::filesystem::path const rel = p.lexically_relative(root);
                if (rel.empty() || rel == ".") return ".";
                return utf8_from_path(rel);
            };
            auto record_err = [&scan_failures](const std::string &label, const std::string &msg) {
                std::cerr << "Error [" << label << "]: " << msg << "\n";
                std::cerr.flush();
                scan_failures.push_back({label, msg});
            };

            std::vector<std::filesystem::path> stack;
            stack.push_back(root);
            std::filesystem::directory_iterator const end;

            while (!stack.empty()) {
                std::filesystem::path const dir = std::move(stack.back());
                stack.pop_back();

                std::error_code dec;
                std::filesystem::directory_iterator dit(dir, dec);
                if (dec) {
                    record_err(rel_label(dir), "cannot open directory: " + dec.message());
                    continue;
                }

                while (dit != end) {
                    std::filesystem::path const cur = dit->path();
                    std::error_code sym_ec;
                    bool const is_sym = dit->is_symlink(sym_ec);
                    if (sym_ec) {
                        record_err(rel_label(cur), "cannot inspect entry: " + sym_ec.message());
                    } else {
                        std::error_code d_ec;
                        bool const is_dir = dit->is_directory(d_ec);
                        if (d_ec) {
                            record_err(rel_label(cur), "cannot inspect directory: " + d_ec.message());
                        } else if (is_dir) {
                            if (!is_sym) {
                                bool skip = false;
                                if (skip_dir_canon != nullptr) {
                                    std::error_code cec;
                                    std::filesystem::path const cur_canon = std::filesystem::weakly_canonical(cur, cec);
                                    if (!cec && cur_canon == *skip_dir_canon) {
                                        skip = true;
                                    }
                                }
                                if (!skip) {
                                    stack.push_back(cur);
                                }
                            }
                        } else {
                            std::error_code f_ec;
                            bool const is_file = dit->is_regular_file(f_ec);
                            if (f_ec) {
                                record_err(rel_label(cur), "cannot inspect file: " + f_ec.message());
                            } else if (is_file) {
                                visit_file(cur);
                            }
                        }
                    }

                    dit.increment(dec);
                    if (dec) {
                        record_err(rel_label(dir), "directory enumeration error: " + dec.message());
                        break;
                    }
                }
            }
        }

        bool is_takx_source(const FolderEntry &e) {
            return e.in_fmt == takio::AudioFormat::Takx || takx::TakxCodec::is_takx_file(e.src_utf8);
        }

        // An uncompressed .wav file goes to the encoder as it is; other files are converted to .wav first.
        bool reads_wav_directly(const FolderConvertOptions &opts, const FolderEntry &e) {
            return !opts.topts.raw_spec.valid && opts.topts.target_pcm_bits == 0 &&
                   takio::is_standard_uncompressed_wav_file(e.src_utf8);
        }

        enum class FolderAction : uint8_t { Skip, Convert, Refuse, AskToReplace };

        struct FolderDecision {
            FolderAction action = FolderAction::Convert;
            std::string reason;      // Refuse: the message. AskToReplace: what the existing file is.
            uint64_t dest_size = 0;  // Skip: the size of the output, which is up to date.
            uint64_t pcm_bytes = 0;  // Convert, when decoding or with retag: the size of the audio in memory.
            bool drops_tags = false; // Convert: the source has tags, and only chunks of its .wav file can hold them.
            // Convert: as far as the headers tell, only the tags of the source are new. Then this is the MD5 of its
            // output in the record.
            std::string retag;
        };

        // What decide_folder_file() knows besides the file itself.
        struct FolderRun {
            explicit FolderRun(const FolderConvertOptions &options) : opts(options) {}

            const FolderConvertOptions &opts;
            std::filesystem::path in_root;
            std::filesystem::path out_root;
            bool in_place = false; // the output folder is the input folder
            std::string cfg_hash;
            std::string root_id;
            std::string root_identity;                 // file_identity() of the input folder
            std::vector<std::filesystem::path> files;  // every file in the input folder
            std::unordered_set<std::string> file_keys; // their paths below it, as in SourceState::src_rel_key
            std::unordered_map<std::string, size_t> dest_counts;
            std::filesystem::path record_path;
            bool record_usable = false; // see FolderRecord
            std::unordered_map<std::string, SourceState> state;
            bool state_updated = false;
            size_t prunable_before = 0; // see is_prunable(); before this run converted anything
            std::optional<std::unordered_map<std::string, std::string>> recorded_files; // file identity -> key
            std::unordered_map<std::string, uint64_t> would_move; // --dry-run: key of a new output -> its size
            // The sources that could not be converted: size -> sample_source_hash(), and name.
            std::unordered_multimap<uint64_t, std::pair<std::string, std::string>> failed;
            std::unordered_map<std::string, std::string> outputs; // of this run: file identity -> source
            // --dry-run, for outputs that do not exist yet: identity of the source -> source, and the extensions
            // of the sources in each folder.
            std::unordered_map<std::string, std::string> planned;
            std::unordered_map<std::string, std::set<std::filesystem::path>> source_exts;
        };

        // Finds a source whose output is the same file as that of `e` although the names differ, because the file
        // system ignores the difference (case, Unicode form). A dry run has no output to look at, so it asks how
        // the file system treats the names of the sources.
        std::string find_same_output(const FolderRun &run, const FolderEntry &e, bool dest_exists) {
            if (dest_exists) {
                auto const it = run.outputs.find(file_identity(e.dest_fs));
                return it != run.outputs.end() ? it->second : std::string{};
            }
            auto const exts = run.source_exts.find(utf8_from_path(e.src_fs.parent_path()));
            if (exts == run.source_exts.end()) return {};
            for (const auto &ext : exts->second) {
                if (ext == e.src_fs.extension()) continue;
                std::filesystem::path sibling = e.src_fs;
                sibling.replace_extension(ext);
                auto const it = run.planned.find(file_identity(sibling));
                if (it != run.planned.end()) return it->second;
            }
            return {};
        }

        std::string same_output_message(const FolderEntry &e, const std::string &other) {
            return "destination path collision for '" + e.dest_utf8 + "': on this file system it is the output of '" +
                   other + "'";
        }

        void remember_output(FolderRun &run, const FolderEntry &e) {
            if (std::string const id = file_identity(e.dest_fs); !id.empty()) {
                run.outputs.emplace(id, e.rel_utf8);
            } else if (run.opts.dry_run) {
                if (std::string const src_id = file_identity(e.src_fs); !src_id.empty()) {
                    run.planned.emplace(src_id, e.rel_utf8);
                }
            }
        }

        // Both directions in one folder: song.wav was made from song.takx, and now song.takx would be made from
        // song.wav.
        bool source_was_made_from_destination(const FolderRun &run, const FolderEntry &e) {
            if (!run.in_place) return false;
            auto const it = run.state.find(e.rel_src_key);
            if (it == run.state.end() || it->second.src_rel_key != e.rel_dest_key) return false;
            if (it->second.root_id == run.root_id) return true;
            // The folder was moved since, or the output was moved here from elsewhere.
            std::error_code ec;
            uintmax_t const dest_size = std::filesystem::file_size(e.dest_fs, ec);
            long long dest_mtime = 0;
            return !ec && it->second.src_size == static_cast<uint64_t>(dest_size) &&
                   read_mtime_ticks(e.dest_fs, dest_mtime) && it->second.src_mtime_ticks == dest_mtime;
        }

        // For --dry-run: throws when the start of a file that is not .takx shows that converting it will fail. The real
        // run finds that out by converting.
        void check_start_of_source(const FolderConvertOptions &opts, const FolderEntry &e) {
            if (e.in_fmt == takio::AudioFormat::Tak) {
                check_tak_header(e.src_utf8);
                return;
            }
            std::ifstream file;
            std::istringstream converted;
            uint64_t size = e.src_size;
            bool const direct = reads_wav_directly(opts, e);
            if (direct) {
                file.open(e.src_fs, std::ios::binary);
                if (!file) throw std::runtime_error("cannot open input file");
            } else {
                std::string wav = takio::convert_start_to_wav(e.src_utf8, opts.topts);
                size = wav.size();
                converted.str(std::move(wav));
            }
            std::istream &is = direct ? static_cast<std::istream &>(file) : converted;
            if (!opts.use_takx) {
                takenc::Encoder::check_wav_input(is, opts.cfg);
                return;
            }
            takx::TakxConfig cfg;
            cfg.ignore_header_size = opts.cfg.ignore_header_size;
            cfg.require_exact_file = opts.cfg.require_exact_file;
            cfg.wave_metadata_mode = opts.cfg.wave_metadata_mode;
            cfg.lossy_quality = opts.cfg.lossy_quality;
            takx::TakxCodec::check_wav_input(is, size, cfg);
        }

        // Why a source cannot be converted, as far as its header tells; empty when it can. Throws when the header
        // of a .takx file is damaged.
        std::string find_unsupported_source(const FolderConvertOptions &opts, const FolderEntry &e, FolderDecision &d) {
            bool const decoding = opts.decode_to != takio::AudioFormat::Unknown;
            bool const wants_tags = opts.decode_to == takio::AudioFormat::Wav && opts.topts.copy_tags;
            // A source that is larger than its audio holds other chunks of a .wav file, which are in memory too.
            auto const set_pcm_bytes = [&](uint64_t samples, uint64_t channels, int bits) {
                d.pcm_bytes =
                    std::max(takio::widest_pcm_bytes(samples * channels, bits, opts.topts.target_pcm_bits), e.src_size);
            };
            if (opts.require_correction && e.sidecar_sig == "none") {
                return "-c requires the correction file '" + e.src_utf8 + "c', which does not exist";
            }
            if (!decoding && opts.cfg.require_exact_file &&
                (opts.cfg.lossy_quality >= 0 || opts.cfg.wave_metadata_mode == 0 || opts.cfg.ignore_header_size ||
                 opts.topts.target_pcm_bits != 0)) {
                return "--strict-archival restores whole files and cannot be used with -lossy, -wm0, -ihs or "
                       "--pcm-bits";
            }
            if (decoding ? !is_takx_source(e) : e.in_fmt != takio::AudioFormat::Takx) {
                if (decoding) {
                    auto const si = check_tak_header(e.src_utf8);
                    set_pcm_bytes(static_cast<uint64_t>(si.samples), static_cast<uint64_t>(si.channels), si.bps);
                    d.drops_tags = wants_tags && !extract_tak_ape_tags(e.src_utf8).empty();
                } else if (e.in_fmt != takio::AudioFormat::Tak && opts.cfg.require_exact_file &&
                           !reads_wav_directly(opts, e)) {
                    return "--strict-archival requires an uncompressed RIFF/RF64 WAV source file";
                }
                if (opts.dry_run && !decoding) check_start_of_source(opts, e);
                return {};
            }

            takx::TakxStreamInfo const info = takx::TakxCodec::inspect_file(e.src_utf8);
            bool const is_float =
                info.format == takx::SampleFormat::Float32 || info.format == takx::SampleFormat::Float64;
            bool const keeps_samples = opts.topts.target_pcm_bits == 0;
            if (decoding) {
                d.drops_tags = wants_tags && !info.tags.empty();
                set_pcm_bytes(info.total_samples, info.channels, info.bits_per_sample);
                if (opts.decode_to == takio::AudioFormat::Flac && is_float && keeps_samples) {
                    return "FLAC cannot hold floating-point samples; use -f=wav, or --pcm-bits=24 to convert them";
                }
                if (opts.decode_to == takio::AudioFormat::Flac && (info.channels > 8u || info.sample_rate > 655350u)) {
                    return "FLAC supports 1..8 channels and sample rates up to 655350 Hz; use -f=wav";
                }
                return {};
            }
            if (info.channels < 1u || info.channels > 6u || info.sample_rate < 6000u || info.sample_rate > 192000u) {
                return "TAK 2.3.3 encoder supports 1..6 channels and 6000..192000 Hz; source TAK-X stream exceeds "
                       "TAK 2.3.3 encoder limits";
            }
            if (keeps_samples && opts.cfg.lossy_quality < 0 && (is_float || info.format == takx::SampleFormat::Int32)) {
                return "TAK-X source uses 32/64-bit precision, while TAK 2.3.3 lossless supports 8/16/24-bit integer "
                       "PCM; specify --pcm-bits=24 or -lossy";
            }
            return {};
        }

        // Gives a recorded output another key, and its source another name.
        void rename_in_record(FolderRun &run, const std::string &old_key, const FolderEntry &e, SourceState st) {
            st.dst_name = e.dst_name;
            st.src_name = e.src_name;
            st.src_rel_key = e.rel_src_key;
            if (!run.opts.dry_run) {
                append_to_folder_record(run.record_path, run.record_usable,
                                        state_content_line(st) + state_entry_line(e.rel_dest_key, st) +
                                            state_removal_line(old_key));
            }
            run.state.erase(old_key);
            run.state[e.rel_dest_key] = std::move(st);
            run.state_updated = true;
        }

        // The output of a source whose name changed only in a way that the file system ignores (case, Unicode form) is
        // still the same file, but recorded under the old name.
        void find_renamed_record(FolderRun &run, const FolderEntry &e) {
            if (run.state.contains(e.rel_dest_key)) return;
            if (!run.recorded_files) {
                run.recorded_files.emplace();
                for (const auto &[key, st] : run.state) {
                    std::string id = file_identity(run.out_root / path_from_utf8(key));
                    if (!id.empty()) run.recorded_files->emplace(std::move(id), key);
                }
            }
            auto const same_file = run.recorded_files->find(file_identity(e.dest_fs));
            if (same_file == run.recorded_files->end()) return;
            auto const known = run.state.find(same_file->second);
            if (known == run.state.end() || known->second.root_id != run.root_id) return;
            std::filesystem::path const old_source = run.in_root / path_from_utf8(known->second.src_rel_key);
            // The content too, because some file systems give several files the same identity.
            if (file_identity(old_source) == file_identity(e.src_fs) && !known->second.src_hash.empty() &&
                known->second.dst_hash == whole_file_hash(e.dest_fs)) {
                rename_in_record(run, same_file->second, e, known->second);
            }
        }

        bool only_tags_may_be_new(const FolderRun &run, const FolderEntry &e, const SourceState &known,
                                  uint64_t &pcm_bytes);

        // Decides what happens to one file, for both directions and for --dry-run. Writes no output.
        FolderDecision decide_folder_file(FolderRun &run, FolderEntry &e) {
            const FolderConvertOptions &opts = run.opts;
            bool const decoding = opts.decode_to != takio::AudioFormat::Unknown;
            FolderDecision d;
            auto const refuse = [&d](std::string why) {
                d.action = FolderAction::Refuse;
                d.reason = std::move(why);
                return d;
            };

            if (run.dest_counts[e.dest_key] > 1u) {
                return refuse("destination path collision for '" + e.dest_utf8 + "'");
            }
            if (auto const moved = run.would_move.find(e.rel_dest_key); moved != run.would_move.end()) {
                d.action = FolderAction::Skip;
                d.dest_size = moved->second;
                return d;
            }

            e.have_src_mtime = read_mtime_ticks(e.src_fs, e.src_mtime_ticks);
            e.sidecar_sig = compute_sidecar_sig(e, opts);

            std::error_code st_ec;
            bool const dest_taken = std::filesystem::exists(e.dest_fs, st_ec);
            bool const dest_exists = dest_taken && std::filesystem::is_regular_file(e.dest_fs, st_ec);
            if (dest_taken && !dest_exists && !st_ec) {
                return refuse("destination '" + e.dest_utf8 + "' exists and is not a file");
            }
            if (std::string const other = find_same_output(run, e, dest_exists); !other.empty()) {
                return refuse(same_output_message(e, other));
            }

            // A recorded output is up to date when the path below the input folder, size, time and correction file
            // of its source, its own size, and the options are as recorded. When the input folder has another path
            // than the recorded one, it was moved or is a different folder: the content sample tells which.
            // An output that takc did not record is replaced only with -overwrite or on request.
            std::string existing;
            if (dest_exists && !st_ec && !opts.cfg.overwrite) {
                find_renamed_record(run, e);
                auto const state_it = run.state.find(e.rel_dest_key);
                if (state_it == run.state.end()) {
                    existing = "already exists and is not tracked";
                } else {
                    SourceState &known = state_it->second;
                    std::error_code dsz_ec;
                    auto const dest_size = static_cast<uint64_t>(std::filesystem::file_size(e.dest_fs, dsz_ec));
                    bool as_written = !dsz_ec && known.dst_size == dest_size;
                    long long dest_mtime = 0;
                    if (as_written && (decoding || e.copy) &&
                        (!read_mtime_ticks(e.dest_fs, dest_mtime) || known.dst_mtime_ticks != dest_mtime)) {
                        as_written = !known.dst_hash.empty() && known.dst_hash == whole_file_hash(e.dest_fs);
                        if (as_written) {
                            known.dst_mtime_ticks = dest_mtime;
                            run.state_updated = true;
                        }
                    }
                    if (as_written && e.have_src_mtime && e.sidecar_sig != "err" && known.src_size == e.src_size &&
                        known.src_mtime_ticks == e.src_mtime_ticks &&
                        (e.copy ? is_copy(known) : known.cfg_hash == run.cfg_hash) &&
                        known.sidecar_sig == e.sidecar_sig && known.src_rel_key == e.rel_src_key &&
                        (e.copy || is_valid_existing_output(e.dest_utf8, opts)) &&
                        (known.root_id == run.root_id ||
                         known.sample_hash == sample_source_hash(e.src_fs, e.src_size))) {
                        if (known.root_id != run.root_id) {
                            known.root_id = run.root_id;
                            run.state_updated = true;
                        }
                        d.action = FolderAction::Skip;
                        d.dest_size = dest_size;
                        return d;
                    }
                    if (source_was_made_from_destination(run, e)) {
                        existing = "is the file that '" + e.rel_utf8 + "' was made from";
                    } else if ((decoding || e.copy) && !as_written) {
                        existing = "was changed after takc wrote it";
                    } else if (as_written && !e.copy && only_tags_may_be_new(run, e, known, d.pcm_bytes)) {
                        d.retag = known.dst_hash;
                    }
                }
            }

            // A correction file beside the destination belongs to the file that would be replaced. Decoding
            // the new file would pick it up and fail.
            if (!decoding && !e.copy) {
                std::error_code corr_ec;
                std::string const dest_correction = e.dest_utf8 + "c";
                if (std::filesystem::exists(path_from_utf8(dest_correction), corr_ec) || corr_ec) {
                    return refuse("'" + dest_correction +
                                  "' is the correction file of another recording or version; move or delete it before "
                                  "converting");
                }
            }

            try {
                std::string why = e.copy ? std::string() : find_unsupported_source(opts, e, d);
                if (!why.empty()) return refuse(std::move(why));
            } catch (const std::exception &ex) {
                return refuse(ex.what());
            }

            if (!existing.empty()) {
                d.action = FolderAction::AskToReplace;
                d.reason = std::move(existing);
            }
            return d;
        }

        // Encodes one file to `tmp_dest` and checks the result by decoding it. Returns false when the run was
        // interrupted; throws when the file cannot be converted.
        bool encode_folder_file(const FolderConvertOptions &opts, const FolderEntry &e, const std::string &tmp_dest,
                                FolderProgressReporter &progress, StreamHashCapture &hashes) {
            takenc::EncoderConfig eff_cfg = opts.cfg;
            eff_cfg.overwrite = true;
            // Lossy TAK 2.3.3 must verify against the quantized PCM MD5 inside do_encode;
            // lossless modes decode-verify tmp_dest explicitly below.
            eff_cfg.verify = !opts.use_takx && eff_cfg.lossy_quality >= 0;

            std::string eff_in_wav = e.src_utf8;
            takio::TempWavGuard temp_in;
            takio::TempWavGuard temp_conv;
            bool is_orig_wav = false;
            bool direct_source = false;

            auto const tell_from = [&progress, &e](double from, double to) {
                return [&progress, &e, from, to](double share) {
                    progress.tell_share(&e, e.work, from + (to - from) * share);
                };
            };
            // Which part of the time the encoder takes; the check of the new file takes the rest.
            static constexpr double kEncodePart[] = {0.6, 0.75, 0.88, 0.95, 0.98};
            double const encoded = kEncodePart[std::clamp(eff_cfg.preset, 0, 4)];
            tell_from(0.0, 1.0)(0.0);

            if (e.in_fmt == takio::AudioFormat::Tak && opts.use_takx) {
                temp_in.path = takio::make_unique_temp_path("_fxtak.wav");
                is_orig_wav = tak_file_has_wave_meta(e.src_utf8);
                if (opts.topts.copy_tags) {
                    merge_extracted_tags(eff_cfg.ape_tags, extract_tak_ape_tags(e.src_utf8));
                }
                StreamHashCapture src_cap;
                src_cap.expected_source_size = hashes.expected_source_size;
                src_cap.source_correction = hashes.source_correction;
                src_cap.want_source = hashes.want_source;
                src_cap.want_sample = hashes.want_sample;
                src_cap.direct_output = true;
                std::string warning;
                if (do_decode(e.src_utf8, temp_in.path, false, true, true, opts.no_correction, {},
                              opts.require_correction, {}, eff_cfg.threads, &warning, &g_folder_interrupted,
                              &src_cap) != 0) {
                    throw std::runtime_error("failed to decode source .tak stream");
                }
                hashes.source_hash = std::move(src_cap.source_hash);
                hashes.sample_hash = std::move(src_cap.sample_hash);
                if (!warning.empty()) progress.report_error(warning + " (" + e.rel_utf8 + ").");
                if (!is_orig_wav && !eff_cfg.require_exact_file) eff_cfg.wave_metadata_mode = 0;
                if (opts.topts.target_pcm_bits != 0) {
                    bool conv_orig = false;
                    std::map<std::string, std::string> dummy_tags;
                    takio::decode_foreign_to_wav(temp_in.path, opts.topts, temp_conv, eff_in_wav, conv_orig,
                                                 dummy_tags);
                    eff_cfg.wave_metadata_mode = 0;
                } else {
                    eff_in_wav = temp_in.path;
                }
            } else if (e.in_fmt == takio::AudioFormat::Takx && !opts.use_takx) {
                temp_in.path = takio::make_unique_temp_path("_fxtak.wav");
                takx::TakxStreamInfo const xinfo = takx::TakxCodec::inspect_file(e.src_utf8);
                is_orig_wav = xinfo.exact_file_reconstructible;
                if (opts.topts.copy_tags) {
                    merge_extracted_tags(eff_cfg.ape_tags, xinfo.tags);
                }
                StreamHashCapture src_cap;
                src_cap.expected_source_size = hashes.expected_source_size;
                src_cap.source_correction = hashes.source_correction;
                src_cap.want_source = hashes.want_source;
                src_cap.want_sample = hashes.want_sample;
                src_cap.direct_output = true;
                std::string warning;
                if (do_takx_decode(e.src_utf8, temp_in.path, false, true, opts.no_correction, {},
                                   opts.require_correction, eff_cfg.threads, {}, false, &warning, &g_folder_interrupted,
                                   &src_cap) != 0) {
                    throw std::runtime_error("failed to decode source .takx stream");
                }
                hashes.source_hash = std::move(src_cap.source_hash);
                hashes.sample_hash = std::move(src_cap.sample_hash);
                if (!warning.empty()) progress.report_error(warning + " (" + e.rel_utf8 + ").");
                if (opts.no_correction && xinfo.is_lossy) is_orig_wav = false;
                if (!is_orig_wav && !eff_cfg.require_exact_file) eff_cfg.wave_metadata_mode = 0;
                if (opts.topts.target_pcm_bits != 0 ||
                    (xinfo.format == takx::SampleFormat::Float64 && eff_cfg.lossy_quality >= 0)) {
                    bool conv_orig = false;
                    std::map<std::string, std::string> dummy_tags;
                    takio::TranscodeOptions conv_topts = opts.topts;
                    conv_topts.target_is_tak233 = true;
                    conv_topts.target_is_lossy_tak = (eff_cfg.lossy_quality >= 0);
                    takio::decode_foreign_to_wav(temp_in.path, conv_topts, temp_conv, eff_in_wav, conv_orig,
                                                 dummy_tags);
                    eff_cfg.wave_metadata_mode = 0;
                } else {
                    eff_in_wav = temp_in.path;
                }
            } else {
                std::map<std::string, std::string> ext_tags;
                std::vector<std::string> file_warnings;
                takio::TranscodeOptions eff_topts = opts.topts;
                eff_topts.warnings = &file_warnings;
                if (reads_wav_directly(opts, e)) {
                    direct_source = true;
                    ext_tags = takio::read_wav_tags(e.src_utf8, eff_topts);
                } else {
                    takio::decode_foreign_to_wav(e.src_utf8, eff_topts, temp_in, eff_in_wav, is_orig_wav, ext_tags);
                    if (!is_orig_wav) eff_cfg.wave_metadata_mode = 0;
                }
                for (const auto &w : file_warnings) {
                    progress.report_error(w);
                }
                merge_extracted_tags(eff_cfg.ape_tags, ext_tags);
            }

            if (g_folder_interrupted.load(std::memory_order_relaxed)) return false;

            StreamHashCapture enc_cap;
            enc_cap.expected_source_size = hashes.expected_source_size;
            enc_cap.source_correction = hashes.source_correction;
            enc_cap.want_source = direct_source && hashes.want_source;
            enc_cap.want_sample = direct_source && hashes.want_sample;
            // TAK 2.3.3 seeks back to patch metadata headers at EOF, so hashing during encode would be discarded;
            // verify_encoded() captures the final .tak digest sequentially right below.
            enc_cap.want_output = hashes.want_output && opts.use_takx;
            enc_cap.direct_output = true;
            enc_cap.progress = tell_from(0.0, encoded);

            int enc_rc = 0;
            if (opts.use_takx) {
                enc_rc = do_takx_encode(eff_in_wav, tmp_dest, eff_cfg, opts.takx_no_pitch, opts.takx_no_sparse,
                                        opts.takx_no_nlms, opts.takx_no_adaptive, true, &enc_cap);
            } else {
                std::string warning;
                enc_rc = do_encode(eff_in_wav, tmp_dest, eff_cfg, true, &warning, &enc_cap);
                if (!warning.empty()) progress.report_error(warning + " (" + e.rel_utf8 + ").");
            }
            if (enc_rc != 0) {
                throw std::runtime_error("encode failed");
            }
            if (direct_source) {
                hashes.source_hash = std::move(enc_cap.source_hash);
                hashes.sample_hash = std::move(enc_cap.sample_hash);
            }
            hashes.output_hash = std::move(enc_cap.output_hash);

            if (opts.use_takx) {
                takx::TakxDecodeOptions vopts;
                vopts.verify_only = true;
                vopts.verify_md5 = true;
                vopts.threads = eff_cfg.threads;
                vopts.ignore_correction = true;
                vopts.progress = [tell = tell_from(encoded, 1.0)](uint64_t done, uint64_t total) {
                    if (total > 0u) tell(static_cast<double>(done) / static_cast<double>(total));
                };
                if (hashes.output_hash.empty()) {
                    std::filesystem::path const tmp_fs = path_from_utf8(tmp_dest);
                    std::error_code sz_ec;
                    uintmax_t const out_sz = std::filesystem::file_size(tmp_fs, sz_ec);
                    HashingInputStreambuf verify_in(0u, false, &g_folder_interrupted);
                    if (!verify_in.open(tmp_fs)) throw std::runtime_error("TAK-X: cannot open encoded output");
                    std::istream verify_stream(&verify_in);
                    takx::TakxCodec::decode_stream(verify_stream, nullptr, vopts, nullptr);
                    if (!sz_ec) {
                        std::string unused_sample;
                        (void)verify_in.finish(static_cast<uint64_t>(out_sz), {}, hashes.output_hash, unused_sample);
                    }
                } else {
                    takx::TakxCodec::decode_file(tmp_dest, {}, vopts);
                }
            } else if (eff_cfg.lossy_quality < 0) {
                std::string *tak_hash_ptr = hashes.output_hash.empty() ? &hashes.output_hash : nullptr;
                if (verify_encoded(eff_in_wav, tmp_dest, eff_cfg.ignore_header_size, true, true, true, {},
                                   tak_hash_ptr) != 0) {
                    throw std::runtime_error("post-encode decode verification failed");
                }
            }
            return true;
        }

        // Of a .takx or .tak file.
        std::map<std::string, std::string> tags_in_file(const std::string &path, takio::AudioFormat fmt) {
            return fmt == takio::AudioFormat::Takx ? takx::TakxCodec::inspect_file(path).tags
                                                   : extract_tak_ape_tags(path);
        }

        // Whether decoding a .takx or .tak file gives other parts of a .wav file than its samples.
        bool has_wave_chunks(const std::string &path, takio::AudioFormat fmt) {
            if (fmt == takio::AudioFormat::Tak) return tak_file_has_wave_meta(path);
            takx::TakxStreamInfo const info = takx::TakxCodec::inspect_file(path);
            return info.has_wave_meta || info.exact_file_reconstructible;
        }

        // Whether a .wav file made from a .takx or .tak file lacks tags of that. Its own chunks can hold them.
        bool lacks_tags_of(const FolderEntry &e, const std::string &wav) {
            takio::TranscodeOptions how;
            std::vector<std::string> warnings;
            how.warnings = &warnings;
            auto const there = takio::read_wav_tags(wav, how);
            auto const wanted = tags_in_file(e.src_utf8, e.in_fmt);
            return !std::includes(there.begin(), there.end(), wanted.begin(), wanted.end());
        }

        // The other direction: a .tak or .takx file to .flac or .wav. The checksums of the source are verified, and
        // a new .flac file is decoded and compared.
        // `warning` receives a line about parts of the source that are ignored or missing.
        bool decode_folder_file(const FolderConvertOptions &opts, const FolderEntry &e, const std::string &tmp_dest,
                                std::string &warning, StreamHashCapture &hashes, FolderProgressReporter &progress) {
            bool const is_takx = is_takx_source(e);
            // Reading a file is a small part of the work when a .flac file has to be made and checked.
            double const decoded = opts.decode_to == takio::AudioFormat::Wav ? 1.0 : 0.2;
            auto const tell = [&progress, &e](double share) { progress.tell_share(&e, e.work, share); };
            tell(0.0);
            auto const decode_to_wav = [&](const std::string &wav_path, StreamHashCapture &cap) {
                int const rc = is_takx ? do_takx_decode(e.src_utf8, wav_path, false, true, opts.no_correction, {},
                                                        opts.require_correction, opts.cfg.threads, {}, false, &warning,
                                                        &g_folder_interrupted, &cap)
                                       : do_decode(e.src_utf8, wav_path, false, true, true, opts.no_correction, {},
                                                   opts.require_correction, {}, opts.cfg.threads, &warning,
                                                   &g_folder_interrupted, &cap);
                if (!warning.empty()) warning += " (" + e.rel_utf8 + ").";
                if (rc != 0) throw std::runtime_error("decode failed");
            };
            if (opts.decode_to == takio::AudioFormat::Wav && opts.topts.target_pcm_bits == 0) {
                hashes.progress = tell;
                decode_to_wav(tmp_dest, hashes); // restores the header and the other chunks of the original too
                return true;
            }

            takio::TempWavGuard temp_wav;
            temp_wav.path = takio::make_unique_temp_path("_fdec.wav");
            StreamHashCapture dec_cap;
            dec_cap.expected_source_size = hashes.expected_source_size;
            dec_cap.source_correction = hashes.source_correction;
            dec_cap.want_source = hashes.want_source;
            dec_cap.want_sample = hashes.want_sample;
            dec_cap.want_output = false;
            dec_cap.direct_output = true;
            dec_cap.progress = [tell, decoded](double share) { tell(decoded * share); };
            decode_to_wav(temp_wav.path, dec_cap);
            hashes.source_hash = std::move(dec_cap.source_hash);
            hashes.sample_hash = std::move(dec_cap.sample_hash);
            if (g_folder_interrupted.load(std::memory_order_relaxed)) return false;

            std::map<std::string, std::string> tags = opts.cfg.ape_tags;
            if (opts.topts.copy_tags) {
                merge_extracted_tags(tags, tags_in_file(e.src_utf8, e.in_fmt));
            }
            takio::TranscodeOptions topts = opts.topts;
            topts.copy_tags = true; // --no-tags is about the tags of the source, which `tags` then lacks
            topts.verify_output = true;
            topts.cancel = &g_folder_interrupted;
            topts.progress = [tell, decoded](double share) { tell(decoded + (0.85 - decoded) * share); };
            topts.output_md5_out = hashes.want_output ? &hashes.output_hash : nullptr;
            takio::encode_wav_to_foreign(temp_wav.path, tmp_dest, opts.decode_to, topts, tags);
            return true;
        }

        thread_local std::string *g_collected_messages = nullptr;

        // While it exists, a thread that has set g_collected_messages writes there instead of to stderr, so that the
        // messages about several files do not mix.
        class StderrCollector : public std::streambuf {
          public:
            StderrCollector() : stderr_buf_(std::cerr.rdbuf(this)) {}
            ~StderrCollector() override { std::cerr.rdbuf(stderr_buf_); }
            StderrCollector(const StderrCollector &) = delete;
            StderrCollector &operator=(const StderrCollector &) = delete;

          protected:
            int_type overflow(int_type ch) override {
                if (traits_type::eq_int_type(ch, traits_type::eof())) return traits_type::not_eof(ch);
                char const c = traits_type::to_char_type(ch);
                return xsputn(&c, 1) == 1 ? ch : traits_type::eof();
            }
            std::streamsize xsputn(const char *text, std::streamsize n) override {
                if (g_collected_messages == nullptr) return stderr_buf_->sputn(text, n);
                g_collected_messages->append(text, static_cast<size_t>(n));
                return n;
            }
            int sync() override { return g_collected_messages == nullptr ? stderr_buf_->pubsync() : 0; }

          private:
            std::streambuf *stderr_buf_;
        };

        // Collects what this thread writes to stderr while it exists.
        class MessageCapture {
          public:
            // Several threads cannot do this at once. Where a job already collects messages, they stay with it.
            MessageCapture() {
                if (g_collected_messages != nullptr) return;
                collector_.emplace();
                g_collected_messages = &text_;
            }
            ~MessageCapture() {
                if (collector_) g_collected_messages = nullptr;
            }
            MessageCapture(const MessageCapture &) = delete;
            MessageCapture &operator=(const MessageCapture &) = delete;

          private:
            std::optional<StderrCollector> collector_;
            std::string text_;
        };

        // A converted file under its temporary name.
        struct ConvertedFile {
            bool complete = false;     // false: failed or interrupted
            bool retagged = false;     // the audio is that of the existing output; false after retag_copy(): convert
            std::string error;         // why it failed
            std::string messages;      // for stderr
            std::string source_sample; // see sample_source_hash()
            std::string source_hash;   // see source_hash()
            std::string hash;          // whole_file_hash() of the converted file
            uint64_t size = 0;
        };

        void copy_bytes(std::istream &is, std::ostream &os, uint64_t end);

        ConvertedFile copy_source(const FolderEntry &e, const std::string &tmp_dest, FolderProgressReporter &progress) {
            ConvertedFile out;
            if (g_folder_interrupted.load(std::memory_order_relaxed)) return out;
            progress.tell_share(&e, e.work, 0.0);
            try {
                {
                    std::ifstream is(e.src_fs, std::ios::binary);
                    if (!is) throw std::runtime_error("cannot open input file");
                    std::ofstream os(path_from_utf8(tmp_dest), std::ios::binary | std::ios::trunc);
                    copy_bytes(is, os, e.src_size);
                    os.close();
                    if (!os) throw std::runtime_error("cannot write the copy");
                }
                out.source_sample = sample_source_hash(e.src_fs, e.src_size);
                out.source_hash = source_hash(e);
                out.hash = whole_file_hash(path_from_utf8(tmp_dest));
                if (g_folder_interrupted.load(std::memory_order_relaxed)) return out;
                if (out.hash.empty() || out.hash != out.source_hash) {
                    throw std::runtime_error("the copy is not the same as the file, which may have changed meanwhile");
                }
                out.size = e.src_size;
                out.complete = true;
            } catch (const std::exception &ex) {
                out.error = ex.what();
            }
            return out;
        }

        // The part of a conversion that depends on no other file. Runs on a worker thread when several files are
        // converted at the same time.
        ConvertedFile convert_folder_file(const FolderConvertOptions &opts, const FolderEntry &e,
                                          const std::string &tmp_dest, FolderProgressReporter &progress) {
            if (e.copy) return copy_source(e, tmp_dest, progress);
            ConvertedFile out;
            if (g_folder_interrupted.load(std::memory_order_relaxed)) return out;
            bool const decoding = opts.decode_to != takio::AudioFormat::Unknown;
            try {
                // Multi-threaded .tak decoding uses barrier-synchronized frame batches where the main thread
                // reads input while workers wait; hashing the .tak source asynchronously overlaps with decode.
                bool const stream_source =
                    decoding ? (is_takx_source(e) || opts.cfg.threads == 1)
                             : (reads_wav_directly(opts, e) ||
                                (e.in_fmt == takio::AudioFormat::Tak && opts.use_takx && opts.cfg.threads == 1) ||
                                (e.in_fmt == takio::AudioFormat::Takx && !opts.use_takx));

                StreamHashCapture hashes;
                hashes.expected_source_size = e.src_size;
                if (e.sidecar_sig.starts_with("1:")) hashes.source_correction = path_from_utf8(e.src_utf8 + "c");
                hashes.want_source = stream_source;
                hashes.want_sample = stream_source;
                hashes.want_output = true;
                hashes.direct_output = true;

                std::future<std::string> async_source;
                if (!stream_source) {
                    out.source_sample = sample_source_hash(e.src_fs, e.src_size);
                    // Beside the conversion, which leaves threads idle at times, or after it when only one may be used.
                    async_source = std::async(opts.cfg.threads == 1 ? std::launch::deferred
                                                                    : std::launch::async | std::launch::deferred,
                                              source_hash, std::cref(e));
                }

                if (!(decoding ? decode_folder_file(opts, e, tmp_dest, out.messages, hashes, progress)
                               : encode_folder_file(opts, e, tmp_dest, progress, hashes))) {
                    return out;
                }
                std::error_code ec;
                uintmax_t const size = std::filesystem::file_size(path_from_utf8(tmp_dest), ec);
                if (ec || size == 0u) throw std::runtime_error("encoded output file is empty");
                out.size = static_cast<uint64_t>(size);
                out.hash = !hashes.output_hash.empty() ? std::move(hashes.output_hash)
                                                       : whole_file_hash(path_from_utf8(tmp_dest));
                if (stream_source) {
                    out.source_hash = !hashes.source_hash.empty() ? std::move(hashes.source_hash) : source_hash(e);
                    out.source_sample = !hashes.sample_hash.empty() ? std::move(hashes.sample_hash)
                                                                    : sample_source_hash(e.src_fs, e.src_size);
                } else {
                    out.source_hash = async_source.get();
                }
                out.complete = true;
            } catch (const std::exception &ex) {
                if (!g_folder_interrupted.load(std::memory_order_relaxed)) out.error = ex.what();
            }
            return out;
        }

        ConvertedFile retag_copy(const FolderConvertOptions &opts, const FolderEntry &e, const std::string &copy_hash,
                                 const std::string &tmp_dest);

        std::string shown_name(const std::string &name) {
            return utf8_from_path(path_from_utf8(name).make_preferred());
        }

        bool is_missing(const std::filesystem::path &p) {
            std::error_code ec;
            return std::filesystem::symlink_status(p, ec).type() == std::filesystem::file_type::not_found;
        }

        // --restore keeps a damaged original beside the restored one: song.wav.damaged, song.wav.damaged2, and so on.
        constexpr int kDamagedNames = 99;

        std::filesystem::path damaged_name(const std::filesystem::path &original, int n) {
            std::filesystem::path name = original;
            name += n == 1 ? std::string(".damaged") : ".damaged" + std::to_string(n);
            return name;
        }

        // The damaged file of an original, with the recorded size and time if `recorded` is given. Empty when there is
        // none.
        std::filesystem::path find_damaged_original(const std::filesystem::path &original,
                                                    const SourceState *recorded) {
            for (int n = 1; n <= kDamagedNames; ++n) {
                std::filesystem::path file = damaged_name(original, n);
                std::error_code ec;
                if (std::filesystem::symlink_status(file, ec).type() != std::filesystem::file_type::regular) continue;
                long long mtime = 0;
                if (recorded == nullptr || (std::filesystem::file_size(file, ec) == recorded->src_size && !ec &&
                                            read_mtime_ticks(file, mtime) && mtime == recorded->src_mtime_ticks)) {
                    return file;
                }
            }
            return {};
        }

        // True when nothing has the name of a recorded source. An error other than "not found" does not count. `doubt`
        // is the deepest folder on the way that is still there, if it is empty or cannot be read: a drive may be
        // missing there.
        bool source_is_gone(const FolderRun &run, const SourceState &st, std::string &doubt) {
            doubt.clear();
            std::filesystem::path const name = path_from_utf8(st.src_name.empty() ? st.src_rel_key : st.src_name);
            if (run.file_keys.contains(st.src_rel_key) || !is_missing(run.in_root / name)) return false;
            std::filesystem::path folder = name.parent_path();
            while (!folder.empty() && is_missing(run.in_root / folder)) folder = folder.parent_path();
            std::error_code ec;
            std::filesystem::directory_iterator const first(folder.empty() ? run.in_root : run.in_root / folder, ec);
            if (ec || first == std::filesystem::directory_iterator()) {
                doubt = folder.empty() ? "." : utf8_from_path(folder.make_preferred());
            }
            return true;
        }

        // The recorded outputs of this input folder whose source is gone, except those that a source of this run needs.
        std::vector<std::string> find_orphans(FolderRun &run, const std::vector<FolderEntry> &entries) {
            std::unordered_set<std::string> needed;
            needed.reserve(entries.size());
            for (const auto &e : entries) needed.insert(e.rel_dest_key);
            std::vector<std::string> orphans;
            std::vector<std::string> forgotten;
            std::string doubt;
            for (const auto &[key, st] : run.state) {
                if (st.root_id != run.root_id || needed.contains(key) || !source_is_gone(run, st, doubt)) continue;
                bool const gone_too =
                    is_missing(run.out_root / path_from_utf8(st.dst_name.empty() ? key : st.dst_name));
                (gone_too ? forgotten : orphans).push_back(key);
            }
            for (const auto &key : forgotten) {
                run.state.erase(key);
                run.state_updated = true;
            }
            std::sort(orphans.begin(), orphans.end());
            return orphans;
        }

        // The files that --prune must not touch, whatever their name: those of the input folder, and the outputs of the
        // sources that are there.
        std::unordered_set<std::string> find_needed_files(const FolderRun &run,
                                                          const std::vector<FolderEntry> &entries) {
            std::unordered_set<std::string> ids;
            ids.reserve(run.files.size() + entries.size());
            for (const auto &file : run.files) ids.insert(file_identity(file));
            for (const auto &e : entries) ids.insert(file_identity(e.dest_fs));
            return ids; // with the empty identity of a file that is not there
        }

        // Why --prune leaves an output where it is. Empty when it is a file that takc wrote, and all of it is
        // unchanged.
        std::string reason_to_keep(const FolderRun &run, const SourceState &st,
                                   const std::unordered_set<std::string> &needed_files) {
            if (st.src_hash.empty()) return "recorded by an older version of takc";
            std::filesystem::path const name = path_from_utf8(st.dst_name);
            std::filesystem::path file = run.out_root;
            std::error_code ec;
            for (const auto &part : name.parent_path()) {
                file /= part;
                if (std::filesystem::symlink_status(file, ec).type() != std::filesystem::file_type::directory) {
                    return "reached through a link";
                }
            }
            file /= name.filename();
            std::filesystem::file_status const status = std::filesystem::symlink_status(file, ec);
            if (status.type() != std::filesystem::file_type::regular) return "not a file any more";
            if ((status.permissions() & std::filesystem::perms::owner_write) == std::filesystem::perms::none) {
                return "read-only";
            }
            auto const facts = [&file]() {
                std::error_code size_ec;
                long long mtime = 0;
                bool const known = read_mtime_ticks(file, mtime);
                return std::make_tuple(file_identity(file), std::filesystem::file_size(file, size_ec), mtime, known);
            };
            auto const before = facts();
            if (std::get<0>(before).empty() || needed_files.contains(std::get<0>(before))) {
                return "also a file of the input folder, or the output of another source";
            }
            if (std::get<1>(before) != st.dst_size || whole_file_hash(file) != st.dst_hash || facts() != before) {
                return "changed after takc wrote it";
            }
            return {};
        }

        // Removes the folders of an output that is no longer there, as far as they are empty.
        void remove_empty_folders(const FolderRun &run, const std::string &output_name) {
            std::error_code ec;
            for (std::filesystem::path folder = path_from_utf8(output_name).parent_path(); !folder.empty();
                 folder = folder.parent_path()) {
                std::filesystem::path const full = run.out_root / folder;
                if (!std::filesystem::is_empty(full, ec) || ec || !std::filesystem::remove(full, ec)) return;
            }
        }

        struct PruneResult {
            size_t moved = 0;
            size_t deleted = 0;
            size_t kept = 0;
            bool failed = false;
            bool interrupted = false;
        };

        // A source without an output whose content is that of a recorded source that is gone was moved or renamed: its
        // output is moved too.
        void move_outputs(FolderRun &run, std::vector<FolderEntry> &entries, PruneResult &result) {
            std::unordered_multimap<uint64_t, std::string> by_size;
            for (const auto &key : find_orphans(run, entries)) {
                const SourceState &st = run.state.at(key);
                if (!st.src_hash.empty() && (is_copy(st) || st.cfg_hash == run.cfg_hash)) {
                    by_size.emplace(st.src_size, key);
                }
            }
            if (by_size.empty()) return;
            std::unordered_set<std::string> const needed_files = find_needed_files(run, entries);
            auto const extension = [](const std::filesystem::path &file) {
                std::string ext = utf8_from_path(file.extension());
                for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                return ext;
            };

            for (auto &e : entries) {
                auto const [first, last] = by_size.equal_range(e.src_size);
                if (first == last || run.dest_counts[e.dest_key] > 1u || !is_missing(e.dest_fs)) continue;
                // See decide_folder_file().
                if (run.opts.decode_to == takio::AudioFormat::Unknown && !e.copy &&
                    !is_missing(path_from_utf8(e.dest_utf8 + "c"))) {
                    continue;
                }
                long long mtime = 0;
                if (!read_mtime_ticks(e.src_fs, mtime)) continue;
                e.sidecar_sig = compute_sidecar_sig(e, run.opts);
                std::string const hash = source_hash(e);
                std::vector<std::string> same;
                for (auto it = first; it != last; ++it) {
                    const SourceState &st = run.state.at(it->second);
                    if (st.src_hash == hash && st.sidecar_sig == e.sidecar_sig && is_copy(st) == e.copy &&
                        extension(path_from_utf8(st.src_name)) == extension(e.src_fs)) {
                        same.push_back(it->second);
                    }
                }
                std::sort(same.begin(), same.end());
                for (const auto &key : same) {
                    SourceState st = run.state.at(key);
                    std::string doubt;
                    std::string const old_name = st.dst_name;
                    test_point("move");
                    if (!source_is_gone(run, st, doubt) || !reason_to_keep(run, st, needed_files).empty()) continue;
                    if (g_folder_interrupted.load(std::memory_order_relaxed)) break;
                    if (run.opts.dry_run) {
                        run.would_move.emplace(e.rel_dest_key, st.dst_size);
                    } else {
                        st.src_mtime_ticks = mtime;
                        SourceState begun = st;
                        begun.dst_name = e.dst_name;
                        begun.src_name = e.src_name;
                        std::error_code ec;
                        std::filesystem::create_directories(e.dest_fs.parent_path(), ec);
                        if (ec ||
                            !append_to_folder_record(run.record_path, run.record_usable, state_content_line(begun))) {
                            break; // it is converted, or that fails too and says why
                        }
                        test_point("rename");
                        if (!is_missing(e.dest_fs)) break;
                        std::filesystem::rename(run.out_root / path_from_utf8(old_name), e.dest_fs, ec);
                        if (ec) break;
                        test_point("renamed");
                    }
                    auto const used =
                        std::find_if(first, last, [&key](const auto &item) { return item.second == key; });
                    by_size.erase(used);
                    rename_in_record(run, key, e, std::move(st));
                    test_point("moved");
                    if (!run.opts.dry_run) remove_empty_folders(run, old_name);
                    ++result.moved;
                    if (!run.opts.quiet) {
                        std::cout << (run.opts.dry_run ? "Would move: " : "Moved: ") << shown_name(old_name) << " -> "
                                  << shown_name(e.dst_name) << "\n";
                    }
                    break;
                }
                if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                    result.interrupted = true;
                    return;
                }
            }
        }

        // Whether this is an output of this input folder that --prune could delete.
        bool is_prunable(const FolderRun &run, const SourceState &st) {
            return st.root_id == run.root_id && !st.src_hash.empty();
        }

        // Deletes the outputs whose source is gone, if they are as takc wrote them.
        void delete_outputs(FolderRun &run, const std::vector<FolderEntry> &entries, PruneResult &result) {
            std::vector<std::string> const orphans = find_orphans(run, entries);
            if (orphans.empty()) return;
            // The record knows the input folder by its path only, and another drive can have the same path.
            auto const gone_count = std::count_if(orphans.begin(), orphans.end(), [&run](const std::string &key) {
                return is_prunable(run, run.state.at(key));
            });
            if (!run.opts.prune_all && static_cast<size_t>(gone_count) > run.prunable_before / 2u) {
                std::cerr << "Error: --prune deletes nothing, because " << gone_count << " of the "
                          << run.prunable_before
                          << " recorded sources are gone. This may be another drive or folder; if not, use "
                             "--prune=all.\n";
                result.failed = true;
                return;
            }
            std::unordered_set<std::string> const needed_files = find_needed_files(run, entries);
            for (const auto &key : orphans) {
                const SourceState &st = run.state.at(key);
                std::string const name = shown_name(st.dst_name.empty() ? key : st.dst_name);
                test_point("delete");
                std::string reason = reason_to_keep(run, st, needed_files);
                // Last, because reading the output takes time: is the source really gone?
                std::string doubt;
                bool const same_folder = file_identity(run.in_root) == run.root_identity;
                bool const gone = source_is_gone(run, st, doubt);
                if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                    result.interrupted = true;
                    return;
                }
                if (!same_folder || doubt == ".") {
                    std::cerr << "Error: --prune stopped, because the input folder is no longer there.\n";
                    result.failed = true;
                    return;
                }
                if (!gone) continue;
                // A renamed source that could not be converted has no other output. One that cannot be read may be any.
                auto const [first, last] = run.failed.equal_range(st.src_size);
                auto const same = std::find_if(first, last, [&st](const auto &source) {
                    return source.second.first.empty() || source.second.first == st.sample_hash;
                });
                if (reason.empty() && same != last) {
                    reason = "its source may be '" + same->second.second + "', which could not be converted";
                }
                // Where a file cannot have two names, a restoration that was ended leaves only the damaged file.
                if (std::filesystem::path const damaged = find_damaged_original(
                        run.in_root / path_from_utf8(st.src_name.empty() ? st.src_rel_key : st.src_name), nullptr);
                    reason.empty() && !damaged.empty()) {
                    reason = "its source is there as '" + utf8_from_path(damaged.filename()) +
                             "'; --verify --source --restore puts it back";
                }
                if (reason.empty() && !doubt.empty()) {
                    reason = "the folder '" + doubt + "' of its source is empty, as when a drive is missing";
                }
                if (!reason.empty()) {
                    ++result.kept;
                    if (!run.opts.quiet) {
                        std::cout << (run.opts.dry_run ? "Would keep: " : "Kept: ") << name << " (" << reason << ")\n";
                    }
                    continue;
                }
                if (!run.opts.dry_run) {
                    std::string const output_name = st.dst_name;
                    std::error_code ec;
                    if (!std::filesystem::remove(run.out_root / path_from_utf8(output_name), ec)) {
                        std::cerr << "Error [" << name << "]: cannot delete the output: " << ec.message() << "\n";
                        result.failed = true;
                        continue;
                    }
                    test_point("deleted");
                    append_to_folder_record(run.record_path, run.record_usable, state_removal_line(key));
                    run.state.erase(key);
                    run.state_updated = true;
                    test_point("forgotten");
                    remove_empty_folders(run, output_name);
                }
                ++result.deleted;
                if (!run.opts.quiet) std::cout << (run.opts.dry_run ? "Would delete: " : "Deleted: ") << name << "\n";
            }
        }

        // The number of threads that the decoders use for a file.
        size_t thread_count(int requested) {
            if (requested > 0) return static_cast<size_t>(std::min(requested, 64));
            return std::clamp<size_t>(std::thread::hardware_concurrency(), 1u, 16u);
        }

        // Decoded audio that may be in memory at the same time; a longer file is converted alone.
        constexpr uint64_t kMaxPcmInFlight = (sizeof(void *) >= 8u ? 512ULL : 128ULL) << 20;

        // How the audio of a changed original differs from that of its copy.
        struct AudioChange {
            // Unknown: there is nothing to compare it with. OneSpot: only one place in the file, as after damage.
            enum class Kind : uint8_t { Unknown, SameAudio, OneSpot, Edited };
            Kind kind = Kind::Unknown;
            std::string text; // OneSpot, Edited: how much differs, and where
        };
        // `lossy` says whether the copy was made with -lossy, if that is known: a .tak file does not tell.
        AudioChange compare_changed_audio(const std::filesystem::path &src_fs, takio::AudioFormat src_fmt,
                                          const std::filesystem::path &dst_fs, const SourceState &recorded, int threads,
                                          bool ignore_header_size, std::optional<bool> lossy);

        // Where the comments of an Ogg file end: with the second packet of its first stream. 0 when that is not found.
        uint64_t ogg_comments_end(std::istream &is) {
            uint64_t page = 0u;
            uint32_t packets = 0u;
            std::array<char, 27> head{};
            std::array<char, 255> sizes{};
            std::array<char, 4> stream{};
            while (is.seekg(static_cast<std::streamoff>(page)) && is.read(head.data(), head.size()) &&
                   std::memcmp(head.data(), "OggS", 4u) == 0) {
                auto const count = static_cast<unsigned char>(head[26]);
                if (!is.read(sizes.data(), count)) break;
                if (page == 0u) std::memcpy(stream.data(), &head[14], 4u);
                bool const is_first_stream = std::memcmp(stream.data(), &head[14], 4u) == 0;
                page += 27u + count;
                for (size_t i = 0u; i < count; ++i) {
                    auto const size = static_cast<unsigned char>(sizes[i]);
                    page += size;
                    if (is_first_stream && size < 255u && ++packets == 2u) return page;
                }
            }
            return 0u;
        }

        // For a lossy file of the same size as its copy: the one spot in which they differ, if there is only one of
        // less than 64 KiB and of at most half the file, and it is not among the tags. Empty when it was edited, as
        // far as that shows, or when the copy is not as takc wrote it.
        std::string damaged_spot(const std::filesystem::path &source, const std::filesystem::path &copy,
                                 const SourceState &recorded) {
            constexpr uint64_t kSpot = 64u << 10;
            std::error_code ec;
            if (std::filesystem::file_size(source, ec) != recorded.src_size || ec || recorded.dst_hash.empty() ||
                whole_file_hash(copy) != recorded.dst_hash) {
                return {};
            }
            std::ifstream a(source, std::ios::binary);
            std::ifstream b(copy, std::ios::binary);
            std::vector<char> in_a(1u << 20);
            std::vector<char> in_b(in_a.size());
            uint64_t first = std::numeric_limits<uint64_t>::max();
            uint64_t last = 0u;
            uint64_t size = 0u;
            uint64_t tags_end = ogg_comments_end(b);
            b.clear();
            b.seekg(0);
            std::string tail;
            while (a && b) {
                a.read(in_a.data(), static_cast<std::streamsize>(in_a.size()));
                b.read(in_b.data(), static_cast<std::streamsize>(in_b.size()));
                auto const n = static_cast<size_t>(std::min(a.gcount(), b.gcount()));
                if (size == 0u && n >= 10u && std::memcmp(in_b.data(), "ID3", 3u) == 0) {
                    auto const byte = [&in_b](size_t i) { return static_cast<uint64_t>(in_b[i] & 0x7F); };
                    tags_end = 10u + (byte(6u) << 21) + (byte(7u) << 14) + (byte(8u) << 7) + byte(9u);
                }
                for (size_t i = 0u; i < n; ++i) {
                    if (in_a[i] == in_b[i]) continue;
                    first = std::min(first, size + i);
                    last = size + i;
                }
                size += n;
                tail.append(in_b.data(), n);
                if (tail.size() > 160u) tail.erase(0u, tail.size() - 160u);
            }
            if (first > last || last - first >= std::min(kSpot, size / 2u) || first < tags_end) return {};
            // At the end there can be an APE tag, whose last 32 bytes have its size, and 128 bytes of ID3v1.
            size_t end = tail.size();
            if (end >= 128u && tail.compare(end - 128u, 3u, "TAG") == 0) end -= 128u;
            uint64_t tags_size = tail.size() - end;
            if (end >= 32u && tail.compare(end - 32u, 8u, "APETAGEX") == 0) {
                uint64_t ape_size = (tail[end - 9u] & 0x80) != 0 ? 32u : 0u; // of its header, if it has one
                for (size_t i = 0u; i < 4u; ++i) {
                    ape_size += static_cast<uint64_t>(static_cast<unsigned char>(tail[end - 20u + i])) << (8u * i);
                }
                tags_size += ape_size;
            }
            if (first + tags_size >= size) return {};
            return "bytes " + std::to_string(first) + " to " + std::to_string(last);
        }

        // Why a changed source must not replace the output that was made from it before: only one spot of its audio
        // differs, and that output is still as takc wrote it. Empty when it may. `hash` is the source's source_hash(),
        // or empty when it was not taken yet.
        std::string reason_to_keep_output(const FolderRun &run, const FolderEntry &e, std::string hash) {
            auto const known = run.state.find(e.rel_dest_key);
            if (known == run.state.end()) return {};
            const SourceState &st = known->second;
            if (st.src_hash.empty() || st.src_rel_key != e.rel_src_key || !e.have_src_mtime ||
                st.src_size != e.src_size || st.src_mtime_ticks == e.src_mtime_ticks ||
                st.sidecar_sig != e.sidecar_sig ||
                (st.root_id != run.root_id && sample_source_hash(e.src_fs, e.src_size) != st.sample_hash)) {
                return {};
            }
            if (hash.empty()) hash = source_hash(e);
            if (hash == st.src_hash) return {};
            if (e.copy) {
                std::string const spot =
                    is_lossy_music(e.in_fmt) ? damaged_spot(e.src_fs, e.dest_fs, st) : std::string();
                if (spot.empty()) return {};
                return "source has a new date, and only " + spot +
                       " differ from its copy: it was damaged, or edited in one spot; kept existing output. If you "
                       "edited it, delete that output and run again";
            }
            std::optional<bool> lossy;
            if (st.cfg_hash == run.cfg_hash) lossy = run.opts.cfg.lossy_quality >= 0;
            AudioChange const change = compare_changed_audio(e.src_fs, e.in_fmt, e.dest_fs, st, run.opts.cfg.threads,
                                                             run.opts.cfg.ignore_header_size, lossy);
            if (change.kind != AudioChange::Kind::OneSpot) return {};
            return "source has a new date, and " + change.text +
                   ": it was damaged, or edited in one spot; kept existing output. If you edited it, delete that "
                   "output "
                   "and convert again. If not, --verify --source <in> <out> prints the command that brings it back";
        }

        // One file on its way from the decision to its final name.
        struct FolderJob {
            FolderEntry *entry = nullptr;
            FolderDecision decision;
            std::string replaces; // identity of the existing output
            std::string tmp_dest;
            PartialOutputFile tmp_guard;
            std::future<ConvertedFile> result;

            [[nodiscard]] bool running() const {
                return result.valid() && result.wait_for(std::chrono::seconds(0)) != std::future_status::ready;
            }
        };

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

        FolderRun run(opts);
        run.in_root = in_root;
        run.out_root = out_root;
        run.root_identity = file_identity(in_root);
        run.in_place =
            out_base == in_base || (!run.root_identity.empty() && file_identity(out_root) == run.root_identity);
        if (opts.prune && run.in_place) {
            std::cerr << "Error: --prune needs an output folder that is not the input folder.\n";
            return 1;
        }

        bool const out_nested_in_in = (out_base != in_base) && is_path_within(out_base, in_base);
        bool const decoding = opts.decode_to != takio::AudioFormat::Unknown;
        std::string const out_ext = decoding        ? takio::default_extension_for_format(opts.decode_to)
                                    : opts.use_takx ? ".takx"
                                                    : ".tak";

        if (opts.copy_others && run.in_place) {
            std::cerr << "Error: --copy-others needs an output folder that is not the input folder.\n";
            return 1;
        }

        size_t left_out = 0; // files that are neither converted nor copied
        size_t copyable = 0; // of these, the ones that --copy-others copies
        std::vector<FolderEntry> entries;
        std::vector<FolderFailure> failures;
        scan_directory_tree(in_root, out_nested_in_in ? &out_base : nullptr, failures,
                            [&](const std::filesystem::path &cur) {
                                std::filesystem::path const rel = cur.lexically_relative(in_root);
                                run.files.push_back(cur);
                                run.file_keys.insert(normalize_collision_key(rel));

                                std::string const cur_name = utf8_from_path(cur.filename());
                                if (is_temp_artifact_name(cur_name)) return;

                                std::string const cur_utf8 = utf8_from_path(cur);
                                takio::AudioFormat const fmt = takio::detect_format_from_path(cur_utf8);
                                bool const can_copy = is_lossy_music(fmt) || belongs_to_music(cur);
                                bool const copy = opts.copy_others && can_copy;
                                if (!copy && !is_supported_folder_input(fmt, opts)) {
                                    // Correction files belong to the file beside them.
                                    std::string const ext = utf8_from_path(cur.extension());
                                    if (ext != ".takc" && ext != ".takxc" && cur_name != ".takc_state.tsv") ++left_out;
                                    copyable += can_copy ? 1u : 0u;
                                    return;
                                }

                                std::filesystem::path dest_rel = rel;
                                if (!copy) dest_rel.replace_extension(path_from_utf8(out_ext));
                                std::filesystem::path const dest_fs = out_root / dest_rel;

                                FolderEntry entry;
                                entry.src_fs = cur;
                                entry.src_utf8 = cur_utf8;
                                entry.rel_utf8 = utf8_from_path(rel);
                                entry.dest_fs = dest_fs;
                                entry.dest_utf8 = utf8_from_path(dest_fs);
                                entry.dest_key = normalize_collision_key(dest_fs);
                                entry.rel_dest_key = normalize_collision_key(dest_rel);
                                entry.rel_src_key = normalize_collision_key(rel);
                                entry.dst_name = recorded_name(dest_rel);
                                entry.src_name = recorded_name(rel);
                                entry.in_fmt = fmt;
                                entry.copy = copy;
                                std::error_code sz_ec;
                                uintmax_t const sz = std::filesystem::file_size(cur, sz_ec);
                                entry.src_size = sz_ec ? 0u : static_cast<uint64_t>(sz);
                                entries.push_back(std::move(entry));
                            });

        std::sort(entries.begin(), entries.end(),
                  [](const FolderEntry &a, const FolderEntry &b) { return a.rel_utf8 < b.rel_utf8; });

        if (entries.empty() && failures.empty()) {
            std::cerr << "Error: no " << (decoding ? ".takx or .tak" : "supported audio") << " file found in '"
                      << opts.input_dir << "'.\n";
            return 1;
        }

        InterruptGuard const sig_guard;
        run.cfg_hash = compute_folder_config_fingerprint(opts);
        run.root_id = input_root_id(in_base);
        run.record_path = out_root / ".takc_state.tsv";
        FolderRecord record = load_folder_record(run.record_path);
        run.record_usable = record.usable;
        run.state = std::move(record.outputs);
        run.state_updated = record.interrupted;
        // An interrupted run may have given a file its name without recording that.
        for (auto &[key, st] : record.begun) {
            std::filesystem::path const file = out_root / path_from_utf8(st.dst_name);
            if (std::filesystem::symlink_status(file, ec).type() == std::filesystem::file_type::regular &&
                std::filesystem::file_size(file, ec) == st.dst_size && whole_file_hash(file) == st.dst_hash) {
                run.state[key] = std::move(st);
            }
        }
        if (record.damaged && record.usable && !opts.dry_run) write_folder_record(run.record_path, run.state);
        run.prunable_before =
            static_cast<size_t>(std::count_if(run.state.begin(), run.state.end(),
                                              [&run](const auto &output) { return is_prunable(run, output.second); }));
        // Detect destination path collisions (e.g. track.wav + track.flac -> track.takx).
        run.dest_counts.reserve(entries.size());
        for (const auto &e : entries) {
            ++run.dest_counts[e.dest_key];
            if (opts.dry_run) run.source_exts[utf8_from_path(e.src_fs.parent_path())].insert(e.src_fs.extension());
        }

        // Only when all of the input folder was read and all of the record is known can a missing name mean anything.
        bool const saw_all_sources = failures.empty() && !run.root_identity.empty();
        bool const can_prune = opts.prune && saw_all_sources && !record.damaged;
        PruneResult pruned;
        if (opts.prune && !can_prune) {
            std::cerr << "Error: --prune moves and deletes nothing, because "
                      << (saw_all_sources ? "the record '" + utf8_from_path(run.record_path) +
                                                "' is damaged or was written by another version of takc"
                                          : std::string("the input folder could not be read completely"))
                      << ".\n";
            pruned.failed = true;
        }
        if (can_prune && !opts.cfg.overwrite) move_outputs(run, entries, pruned);

        size_t converted = 0;
        size_t retagged = 0; // only the tags were new
        size_t copied = 0;
        size_t lossy_converted = 0;
        size_t skipped = 0;
        size_t without_tags = 0;
        uint64_t bytes_before = 0;
        uint64_t bytes_after = 0;
        bool interrupted = pruned.interrupted;

        FolderProgressReporter progress(decoding ? "decode" : "encode", entries.size(),
                                        !opts.quiet && !opts.dry_run && is_stdout_tty());
        auto const report_progress = [&]() {
            progress.advance(converted + retagged + copied + skipped + failures.size(), failures.size());
        };
        auto const change_work = [&progress](FolderEntry &e, uint64_t work) {
            progress.change_work(e.work, work);
            e.work = work;
        };
        for (auto &e : entries) {
            if (!progress.enabled()) break;
            auto const known = opts.cfg.overwrite ? run.state.end() : run.state.find(e.rel_dest_key);
            long long mtime = 0;
            bool const will_skip = known != run.state.end() && known->second.src_size == e.src_size &&
                                   (e.copy ? is_copy(known->second) : known->second.cfg_hash == run.cfg_hash) &&
                                   read_mtime_ticks(e.src_fs, mtime) && mtime == known->second.src_mtime_ticks;
            change_work(e, will_skip ? 0u : e.src_size);
        }
        auto const fail = [&](const FolderEntry &e, const std::string &msg) {
            progress.report_error("Error [" + e.rel_utf8 + "]: " + msg);
            failures.push_back({e.rel_utf8, msg});
            if (can_prune) {
                run.failed.emplace(e.src_size, std::pair(sample_source_hash(e.src_fs, e.src_size), e.rel_utf8));
            }
            report_progress();
        };

        // One file already keeps all threads busy, except when it becomes a .flac file, or when only its tags are new:
        // one thread does that. So there, the threads are shared between several files.
        size_t const threads = thread_count(opts.cfg.threads);
        size_t const at_once = opts.dry_run ? 1u : std::clamp<size_t>(entries.size(), 1u, threads);
        FolderConvertOptions shared_opts = opts;
        shared_opts.cfg.threads = static_cast<int>(threads / at_once);
        std::deque<FolderJob> jobs; // in the order of the files, which is also the order of outputs and messages
        std::optional<StderrCollector> collector;
        std::unique_ptr<takx::WorkerPool> pool; // after `jobs`, so that its threads end first
        // Runs on another thread, if there may be several, and collects its messages.
        auto const start_beside = [&](std::function<ConvertedFile()> make) {
            if (!collector) collector.emplace();
            if (at_once > 1u && pool == nullptr) pool = std::make_unique<takx::WorkerPool>(at_once, 2u * at_once);
            auto task = [make = std::move(make)]() {
                std::string messages;
                g_collected_messages = &messages;
                ConvertedFile file = make();
                g_collected_messages = nullptr;
                messages += file.messages;
                if (messages.ends_with('\n')) messages.pop_back();
                file.messages = std::move(messages);
                return file;
            };
            return pool != nullptr ? pool->submit(std::move(task)) : std::async(std::launch::deferred, std::move(task));
        };

        auto const commit = [&](const FolderEntry &e, FolderJob &job, const ConvertedFile &file) {
            // Another file of this run may have got this name since the decision, when names that differ are the same
            // to the file system.
            std::error_code ec_exists;
            bool const dest_exists = std::filesystem::exists(e.dest_fs, ec_exists);
            if (dest_exists) {
                if (std::string const other = find_same_output(run, e, true); !other.empty()) {
                    throw std::runtime_error(same_output_message(e, other));
                }
            }
            // Never replace an existing output when the source still has its recorded size, modification time, and
            // correction file but a different MD5 (silent rot), unless -overwrite was requested.
            if (!opts.cfg.overwrite && dest_exists) {
                if (auto const prev_it = run.state.find(e.rel_dest_key); prev_it != run.state.end()) {
                    const SourceState &known = prev_it->second;
                    if ((known.root_id == run.root_id ||
                         (!known.sample_hash.empty() && file.source_sample == known.sample_hash)) &&
                        !known.src_hash.empty() && known.src_rel_key == e.rel_src_key && e.have_src_mtime &&
                        e.sidecar_sig != "err" && known.src_size == e.src_size &&
                        known.src_mtime_ticks == e.src_mtime_ticks && known.sidecar_sig == e.sidecar_sig &&
                        file.source_hash != known.src_hash) {
                        std::error_code cur_sz_ec;
                        uintmax_t const cur_sz = std::filesystem::file_size(e.src_fs, cur_sz_ec);
                        long long cur_mtime = 0;
                        bool const still_same_meta = !cur_sz_ec && static_cast<uint64_t>(cur_sz) == e.src_size &&
                                                     read_mtime_ticks(e.src_fs, cur_mtime) &&
                                                     cur_mtime == e.src_mtime_ticks &&
                                                     compute_sidecar_sig(e, opts) == e.sidecar_sig;
                        if (still_same_meta) {
                            throw std::runtime_error(
                                "source content changed while its size and modification time are unchanged (the file "
                                "may be damaged); kept existing output. To put the source back, use --verify --source "
                                "<in> --restore <out>; to replace the output, -overwrite");
                        }
                    }
                }
            }
            if (!opts.cfg.overwrite && dest_exists) {
                std::string const reason = reason_to_keep_output(run, e, file.source_hash);
                if (g_folder_interrupted.load(std::memory_order_relaxed)) return false;
                if (!reason.empty()) throw std::runtime_error(reason);
            }
            bool const direction_changed = source_was_made_from_destination(run, e);
            bool const recordable = e.have_src_mtime && e.sidecar_sig != "err" && !file.source_sample.empty();
            SourceState st;
            if (recordable) {
                st.src_size = e.src_size;
                st.src_mtime_ticks = e.src_mtime_ticks;
                st.dst_size = file.size;
                st.cfg_hash = e.copy ? std::string(kCopyOptions) : run.cfg_hash;
                st.sidecar_sig = e.sidecar_sig;
                st.src_rel_key = e.rel_src_key;
                st.root_id = run.root_id;
                st.sample_hash = file.source_sample;
                if (decoding || e.copy) (void)read_mtime_ticks(path_from_utf8(job.tmp_dest), st.dst_mtime_ticks);
                st.dst_hash = file.hash;
                st.dst_name = e.dst_name;
                st.src_name = e.src_name;
                test_point("begin");
                // Not when the source changed meanwhile: the output may be from before or after that.
                long long mtime = 0;
                if (read_mtime_ticks(e.src_fs, mtime) && mtime == e.src_mtime_ticks &&
                    compute_sidecar_sig(e, opts) == e.sidecar_sig) {
                    st.src_hash = file.source_hash;
                }
                append_to_folder_record(run.record_path, run.record_usable, state_content_line(st));
            }
            test_point("commit");
            atomic_replace_file(job.tmp_dest, e.dest_utf8);
            job.tmp_guard.keep();
            test_point("committed");
            remember_output(run, e);
            if (recordable) {
                append_to_folder_record(run.record_path, run.record_usable, state_entry_line(e.rel_dest_key, st));
                run.state[e.rel_dest_key] = std::move(st);
                if (direction_changed) run.state.erase(e.rel_src_key);
                test_point("recorded");
            }
            return true;
        };

        // Waits for the oldest job and does what is left to do for its file.
        auto const finish_oldest = [&]() {
            FolderJob &job = jobs.front();
            FolderEntry const &e = *job.entry;
            if (job.decision.action == FolderAction::Refuse) {
                fail(e, job.decision.reason);
            } else if (job.decision.action == FolderAction::Skip) {
                bytes_before += e.src_size;
                bytes_after += job.decision.dest_size;
                ++skipped;
                remember_output(run, e);
                report_progress();
            } else if (opts.dry_run) {
                std::string const reason = opts.cfg.overwrite ? std::string() : reason_to_keep_output(run, e, {});
                if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                    interrupted = true;
                } else if (!reason.empty()) {
                    fail(e, reason);
                } else {
                    if (job.decision.drops_tags && !has_wave_chunks(e.src_utf8, e.in_fmt)) ++without_tags;
                    bool const retag = !job.decision.retag.empty();
                    if (!opts.quiet) {
                        std::cout << (e.copy  ? "Would copy: "
                                      : retag ? "Would retag: "
                                              : "Would convert: ")
                                  << e.rel_utf8 << " -> " << e.dest_utf8 << "\n";
                    }
                    ++(e.copy ? copied : retag ? retagged : converted);
                    lossy_converted += !e.copy && is_lossy_music(e.in_fmt) ? 1u : 0u;
                    remember_output(run, e);
                }
            } else {
                ConvertedFile file = job.result.get();
                if (!job.decision.retag.empty() && !file.retagged &&
                    !g_folder_interrupted.load(std::memory_order_relaxed)) {
                    change_work(*job.entry, e.src_size);
                    file = convert_folder_file(opts, e, job.tmp_dest, progress);
                }
                if (file.retagged) test_point("retagged");
                if (!file.messages.empty()) progress.report_error(file.messages);
                if (!file.error.empty()) {
                    fail(e, file.error);
                } else if (!file.complete || g_folder_interrupted.load(std::memory_order_relaxed)) {
                    interrupted = true;
                } else {
                    try {
                        bool const drops_tags = job.decision.drops_tags && lacks_tags_of(e, job.tmp_dest);
                        if (commit(e, job, file)) {
                            without_tags += drops_tags ? 1u : 0u;
                            bytes_before += e.src_size;
                            bytes_after += file.size;
                            ++(e.copy ? copied : file.retagged ? retagged : converted);
                            lossy_converted += !e.copy && is_lossy_music(e.in_fmt) ? 1u : 0u;
                            report_progress();
                        } else {
                            interrupted = true;
                        }
                    } catch (const std::exception &ex) {
                        fail(e, ex.what());
                    }
                }
                progress.finish_work(&e, e.work);
            }
            jobs.pop_front();
        };
        auto const finish_all = [&]() {
            while (!jobs.empty() && !interrupted) finish_oldest();
        };

        for (auto &e : entries) {
            if (interrupted || g_folder_interrupted.load(std::memory_order_relaxed)) {
                interrupted = true;
                break;
            }

            progress.set_current(e.rel_utf8);

            // When a file on its way has the same output, the decision depends on how it ends.
            std::string const replaces = file_identity(e.dest_fs);
            if (!replaces.empty() && std::any_of(jobs.begin(), jobs.end(), [&replaces](const FolderJob &job) {
                    return job.replaces == replaces;
                })) {
                finish_all();
                if (interrupted) break;
            }

            FolderDecision decision = decide_folder_file(run, e);
            if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                interrupted = true;
                break;
            }
            auto const refuse = [&decision](std::string why) {
                decision.action = FolderAction::Refuse;
                decision.reason = std::move(why);
            };
            if (decision.action == FolderAction::AskToReplace) {
                if (opts.dry_run || !stdin_is_terminal()) {
                    refuse("destination file '" + e.dest_utf8 + "' " + decision.reason +
                           "; pass -overwrite to replace it");
                } else {
                    finish_all();
                    if (interrupted) break;
                    if (progress.prompt_overwrite(e.dest_utf8, decision.reason)) {
                        decision.action = FolderAction::Convert;
                    } else {
                        refuse("destination file '" + e.dest_utf8 + "' not overwritten");
                    }
                }
            }
            if (decision.action == FolderAction::Convert && !opts.dry_run) {
                std::error_code mk_ec;
                std::filesystem::path const dest_parent = e.dest_fs.parent_path();
                if (!dest_parent.empty()) std::filesystem::create_directories(dest_parent, mk_ec);
                if (mk_ec) refuse("cannot create output directory: " + mk_ec.message());
            }

            bool const convert = decision.action == FolderAction::Convert && !opts.dry_run;
            // Where only the tags are new, the audio is decoded and copied: little work.
            change_work(e, !convert ? 0u : decision.retag.empty() ? e.src_size : e.src_size / 10u);
            auto const too_much_audio = [&]() {
                uint64_t in_flight = 0;
                for (const auto &job : jobs) in_flight += job.running() ? job.decision.pcm_bytes : 0u;
                return in_flight > 0u && in_flight + decision.pcm_bytes > kMaxPcmInFlight;
            };
            while (convert && !interrupted && too_much_audio()) finish_oldest();
            if (interrupted) break;

            FolderJob &job = jobs.emplace_back();
            job.entry = &e;
            job.decision = decision;
            job.replaces = replaces;
            if (convert) {
                job.tmp_dest = make_sibling_temp_path(e.dest_utf8);
                job.tmp_guard.track(job.tmp_dest);
                if (!decision.retag.empty()) {
                    job.result = start_beside(
                        [&shared_opts, &e, &progress, copy_hash = decision.retag, tmp_dest = job.tmp_dest] {
                            progress.tell_share(&e, e.work, 0.0);
                            return retag_copy(shared_opts, e, copy_hash, tmp_dest);
                        });
                } else if (at_once > 1u && opts.decode_to == takio::AudioFormat::Flac) {
                    job.result = start_beside([&shared_opts, &e, &progress, tmp_dest = job.tmp_dest] {
                        return convert_folder_file(shared_opts, e, tmp_dest, progress);
                    });
                } else {
                    job.result = std::async(std::launch::deferred, [&opts, &e, &progress, tmp_dest = job.tmp_dest] {
                        return convert_folder_file(opts, e, tmp_dest, progress);
                    });
                }
            }
            size_t const most_jobs = pool != nullptr ? 2u * at_once : 0u;
            while (!jobs.empty() && !interrupted && (jobs.size() > most_jobs || !jobs.front().running())) {
                finish_oldest();
            }
        }
        finish_all();
        pool.reset();
        jobs.clear(); // removes the temporary files of an interrupted run
        collector.reset();

        progress.finish(converted + retagged + copied + skipped + failures.size(), failures.size());

        std::vector<std::string> orphans;
        if (can_prune && !interrupted) {
            delete_outputs(run, entries, pruned);
            interrupted = pruned.interrupted || g_folder_interrupted.load(std::memory_order_relaxed);
        } else if (!opts.prune && saw_all_sources && !interrupted) {
            orphans = find_orphans(run, entries);
        }

        if ((converted + retagged + copied > 0u || run.state_updated) && !interrupted && !opts.dry_run) {
            write_folder_record(run.record_path, run.state);
        }

        if (interrupted) {
            std::cerr << "Interrupted: stopped before completing remaining files.\n";
        }
        if (without_tags > 0u) {
            std::cerr << "Warning: " << without_tags
                      << " file(s) have tags, pictures or a cue sheet, which .wav files do not hold; -f=flac keeps "
                         "them.\n";
        }

        // In a folder that is both, a source is often deleted on purpose, once it is converted.
        if (!opts.quiet && !run.in_place) {
            for (const auto &key : orphans) {
                const SourceState &st = run.state.at(key);
                std::cout << "Source is gone: " << shown_name(st.dst_name.empty() ? key : st.dst_name) << "\n";
            }
        }
        auto const print_pruned = [&]() {
            if (opts.prune) {
                std::cout << "Pruned: " << pruned.moved << (opts.dry_run ? " to move, " : " moved, ") << pruned.deleted
                          << (opts.dry_run ? " to delete, " : " deleted, ") << pruned.kept
                          << (opts.dry_run ? " to keep\n" : " kept\n");
            } else if (!orphans.empty()) {
                std::cout << "Sources gone: " << orphans.size()
                          << (run.in_place ? " (their outputs are kept)\n"
                                           : " (their outputs are kept; --prune deletes them)\n");
            }
        };

        auto const print_others = [&]() {
            // In a folder that is both, every file is where the library is.
            if (left_out > 0u && !run.in_place) {
                std::cout << "Left out: " << left_out
                          << (copyable > 0u ? " (--copy-others copies " + std::to_string(copyable) + " of them)\n"
                                            : std::string("\n"));
            }
            if (lossy_converted > 0u) {
                std::cout << "Lossy files " << (opts.dry_run ? "to convert: " : "converted: ") << lossy_converted
                          << (run.in_place ? "\n" : " (--copy-others copies them instead)\n");
            }
        };

        bool const ok = failures.empty() && !interrupted && !pruned.failed;
        if (opts.dry_run) {
            std::cout << "Files: " << entries.size() << " total (" << converted << " to convert, "
                      << (retagged > 0u ? std::to_string(retagged) + " to retag, " : std::string())
                      << (copied > 0u ? std::to_string(copied) + " to copy, " : std::string()) << skipped
                      << " to skip, " << failures.size() << " to fail)\n";
            print_pruned();
            print_others();
            std::cout << "Dry run: nothing was written.\n";
            return ok ? 0 : 1;
        }

        size_t const total = entries.size();
        std::cout << "Files: " << total << " total (" << converted << " converted, "
                  << (retagged > 0u ? std::to_string(retagged) + " retagged, " : std::string())
                  << (copied > 0u ? std::to_string(copied) + " copied, " : std::string()) << skipped << " skipped, "
                  << failures.size() << " failed)\n"
                  << "Bytes: " << bytes_before << " before -> " << bytes_after << " after ("
                  << format_percent_ratio(bytes_after, bytes_before) << ")\n"
                  << "Failures: " << failures.size() << "\n";
        print_pruned();
        print_others();

        return ok ? 0 : 1;
    }

    int do_folder_verify(const FolderVerifyOptions &opts) {
        std::filesystem::path const in_root = path_from_utf8(opts.input_dir);
        std::error_code ec;
        if (!std::filesystem::exists(in_root, ec) || !std::filesystem::is_directory(in_root, ec)) {
            std::cerr << "Error: input folder '" << opts.input_dir << "' does not exist or is not a directory.\n";
            return 1;
        }

        struct VerifyEntry {
            std::string src_utf8;
            std::string rel_utf8;
            takio::AudioFormat fmt = takio::AudioFormat::Unknown;
            uint64_t src_size = 0;
            const SourceState *copy = nullptr; // of a file that --copy-others copied
        };

        FolderRecord const record = load_folder_record(in_root / ".takc_state.tsv");
        std::vector<VerifyEntry> entries;
        for (const auto &[key, st] : record.outputs) {
            std::filesystem::path const file = in_root / path_from_utf8(st.dst_name);
            if (!is_copy(st) ||
                std::filesystem::symlink_status(file, ec).type() != std::filesystem::file_type::regular) {
                continue;
            }
            VerifyEntry entry;
            entry.src_utf8 = utf8_from_path(file);
            entry.rel_utf8 = shown_name(st.dst_name);
            entry.src_size = st.dst_size;
            entry.copy = &st;
            entries.push_back(std::move(entry));
        }
        std::vector<FolderFailure> scan_failures;
        scan_directory_tree(in_root, nullptr, scan_failures, [&](const std::filesystem::path &cur) {
            std::string const cur_name = utf8_from_path(cur.filename());
            if (is_temp_artifact_name(cur_name)) return;

            std::string const cur_utf8 = utf8_from_path(cur);
            takio::AudioFormat const fmt = takio::detect_format_from_path(cur_utf8);
            // Select strictly by extension so zeroed or header-corrupted .takx/.tak files are never skipped.
            if (fmt != takio::AudioFormat::Takx && fmt != takio::AudioFormat::Tak) return;

            std::filesystem::path const rel = cur.lexically_relative(in_root);
            std::error_code sz_ec;
            uintmax_t const sz = std::filesystem::file_size(cur, sz_ec);

            VerifyEntry entry;
            entry.src_utf8 = cur_utf8;
            entry.rel_utf8 = utf8_from_path(rel);
            entry.fmt = fmt;
            entry.src_size = sz_ec ? 0u : static_cast<uint64_t>(sz);
            entries.push_back(std::move(entry));
        });

        if (entries.empty() && scan_failures.empty()) {
            std::cerr << "Error: no .takx or .tak file found in '" << opts.input_dir << "'.\n";
            return 1;
        }

        std::sort(entries.begin(), entries.end(),
                  [](const VerifyEntry &a, const VerifyEntry &b) { return a.rel_utf8 < b.rel_utf8; });

        InterruptGuard const sig_guard;
        size_t verified = 0;
        size_t changed_copies = 0;
        uint64_t bytes_verified = 0;
        std::vector<FolderFailure> failures = std::move(scan_failures);
        bool interrupted = false;

        FolderProgressReporter progress("verify", entries.size(), !opts.quiet && is_stdout_tty());
        for (const auto &e : entries) progress.change_work(0u, e.src_size);

        for (const auto &e : entries) {
            if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                interrupted = true;
                break;
            }

            progress.set_current(e.rel_utf8);
            FileWork work(progress, e.src_size);

            try {
                if (e.copy != nullptr) {
                    std::filesystem::path const file = path_from_utf8(e.src_utf8);
                    std::string const hash = whole_file_hash(file);
                    long long mtime = 0;
                    if (hash.empty()) throw std::runtime_error("cannot be read");
                    if (hash != e.copy->dst_hash) {
                        if (read_mtime_ticks(file, mtime) && mtime == e.copy->dst_mtime_ticks) {
                            throw std::runtime_error("damaged: its content changed, but not its date");
                        }
                        progress.report_error("Note: '" + e.rel_utf8 +
                                              "' was changed after takc copied it, so it cannot be checked.");
                        ++changed_copies;
                    } else {
                        ++verified;
                        bytes_verified += e.src_size;
                    }
                    progress.advance(verified + changed_copies + failures.size(), failures.size());
                    continue;
                }
                bool const is_takx = (e.fmt == takio::AudioFormat::Takx) || takx::TakxCodec::is_takx_file(e.src_utf8);
                if (is_takx) {
                    takx::TakxDecodeOptions vopts;
                    vopts.verify_only = true;
                    vopts.verify_md5 = true;
                    vopts.threads = opts.threads;
                    vopts.ignore_correction = opts.no_correction;
                    vopts.require_correction = opts.require_correction;
                    vopts.progress = [&work](uint64_t done, uint64_t total) {
                        if (total > 0u) work.tell(static_cast<double>(done) / static_cast<double>(total));
                    };
                    uint64_t const ignored = takx::TakxCodec::decode_file(e.src_utf8, {}, vopts).info.trailing_bytes;
                    if (ignored > 0u) {
                        progress.report_error(trailing_bytes_warning(ignored) + " (" + e.rel_utf8 + ").");
                    }
                } else {
                    std::string warning;
                    if (do_decode(e.src_utf8, {}, /*test_only=*/true, /*check_md5=*/true, /*quiet=*/true,
                                  opts.no_correction, {}, opts.require_correction, {}, opts.threads, &warning) != 0) {
                        throw std::runtime_error("TAK verification failed");
                    }
                    if (!warning.empty()) progress.report_error(warning + " (" + e.rel_utf8 + ").");
                }
                ++verified;
                bytes_verified += e.src_size;
            } catch (const std::exception &ex) {
                progress.report_error("Error [" + e.rel_utf8 + "]: " + ex.what());
                failures.push_back({e.rel_utf8, ex.what()});
            }
            progress.advance(verified + changed_copies + failures.size(), failures.size());
        }

        progress.finish(verified + changed_copies + failures.size(), failures.size());

        if (interrupted) {
            std::cerr << "Interrupted: stopped before completing remaining files.\n";
        }

        size_t const total = entries.size();
        std::cout << "Files: " << total << " total (" << verified << " verified, "
                  << (changed_copies > 0u ? std::to_string(changed_copies) + " changed copies, " : std::string())
                  << failures.size() << " failed)\n"
                  << "Bytes: " << bytes_verified << " verified\n"
                  << "Failures: " << failures.size() << "\n";

        return (failures.empty() && !interrupted) ? 0 : 1;
    }

    namespace {

        std::string quote_for_shell(const std::string &arg) {
#ifdef _WIN32
            std::string out = "\"";
            size_t backslashes = 0u;
            for (char const c : arg) {
                if (c == '\\') {
                    ++backslashes;
                } else if (c == '"') {
                    out.append(backslashes * size_t{2} + 1u, '\\');
                    out.push_back('"');
                    backslashes = 0u;
                } else {
                    if (backslashes > 0u) {
                        out.append(backslashes, '\\');
                        backslashes = 0u;
                    }
                    out.push_back(c);
                }
            }
            if (backslashes > 0u) out.append(backslashes * size_t{2}, '\\');
            out.push_back('"');
            return out;
#else
            std::string out = "'";
            for (char const c : arg) {
                if (c == '\'') {
                    out.append("'\\''");
                } else {
                    out.push_back(c);
                }
            }
            out.push_back('\'');
            return out;
#endif
        }

        std::string lower_extension(const std::filesystem::path &p) {
            std::string ext = utf8_from_path(p.extension());
            for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return ext;
        }

        std::string compute_source_sidecar_sig(const std::string &src_utf8, takio::AudioFormat fmt,
                                               bool no_correction) {
            if (no_correction || (fmt != takio::AudioFormat::Takx && fmt != takio::AudioFormat::Tak)) {
                return "0";
            }
            std::filesystem::path const sidecar_fs = path_from_utf8(src_utf8 + "c");
            std::error_code ec;
            bool const ex = std::filesystem::exists(sidecar_fs, ec);
            if (ec) return "err";
            if (!ex) return "none";
            bool const is_file = std::filesystem::is_regular_file(sidecar_fs, ec);
            if (ec) return "err";
            if (!is_file) return "none";
            std::error_code sz_ec;
            uintmax_t const sz = std::filesystem::file_size(sidecar_fs, sz_ec);
            if (sz_ec) return "err";
            long long ticks = 0;
            if (!read_mtime_ticks(sidecar_fs, ticks)) return "err";
            return "1:" + std::to_string(static_cast<uint64_t>(sz)) + ":" + std::to_string(ticks);
        }

        // A file named .tak can hold a TAK-X stream.
        takio::AudioFormat source_format(const std::string &path, const std::string &content) {
            takio::AudioFormat const fmt = takio::detect_format_from_path(path);
            return fmt == takio::AudioFormat::Tak && takx::TakxCodec::is_takx_file(content) ? takio::AudioFormat::Takx
                                                                                            : fmt;
        }
        takio::AudioFormat source_format(const std::string &path) {
            return source_format(path, path);
        }

        bool has_recorded_facts(const std::filesystem::path &src_fs, const SourceState &st) {
            std::error_code ec;
            uintmax_t const size = std::filesystem::file_size(src_fs, ec);
            long long mtime = 0;
            return !ec && static_cast<uint64_t>(size) == st.src_size && read_mtime_ticks(src_fs, mtime) &&
                   mtime == st.src_mtime_ticks;
        }

        // Whether size, modification time, and correction file of a source are those of the record.
        bool source_is_as_recorded(const std::filesystem::path &src_fs, takio::AudioFormat fmt, const SourceState &st) {
            return has_recorded_facts(src_fs, st) &&
                   compute_source_sidecar_sig(utf8_from_path(src_fs), fmt, st.sidecar_sig == "0") == st.sidecar_sig;
        }

        std::string format_stream_desc(const takio::AudioStreamHeader &h) {
            return std::to_string(h.bits_per_sample) + (h.is_float ? "-bit float " : "-bit ") +
                   std::to_string(h.sample_rate) + " Hz " + std::to_string(h.channels) + " ch";
        }

        bool probe_any_audio_header(const std::string &path_utf8, takio::AudioFormat fmt,
                                    takio::AudioStreamHeader &hdr_out, bool &is_lossy_takx_out) {
            hdr_out = takio::AudioStreamHeader{};
            is_lossy_takx_out = false;
            try {
                if (fmt == takio::AudioFormat::Takx) {
                    takx::TakxStreamInfo const info = takx::TakxCodec::inspect_file(path_utf8);
                    is_lossy_takx_out = info.is_lossy;
                    hdr_out.valid = true;
                    hdr_out.sample_rate = info.sample_rate;
                    hdr_out.channels = info.channels;
                    hdr_out.bits_per_sample = info.bits_per_sample;
                    hdr_out.is_float =
                        (info.format == takx::SampleFormat::Float32 || info.format == takx::SampleFormat::Float64);
                    if (info.has_md5) {
                        hdr_out.frames = info.total_samples;
                        hdr_out.audio_md5 =
                            hex_encode_utf8(std::string(reinterpret_cast<const char *>(info.md5.data()), 16u));
                        hdr_out.md5_as_wav = !info.is_lossy;
                    }
                    return true;
                }
                if (fmt == takio::AudioFormat::Tak) {
                    takdecomp::StreamInfo const si = check_tak_header(path_utf8, &hdr_out.audio_md5);
                    hdr_out.frames = static_cast<uint64_t>(si.samples);
                    hdr_out.valid = true;
                    hdr_out.sample_rate = static_cast<uint32_t>(si.sample_rate);
                    hdr_out.channels = static_cast<uint16_t>(si.channels);
                    hdr_out.bits_per_sample = static_cast<uint16_t>(si.bps);
                    hdr_out.is_float = false;
                    hdr_out.md5_as_wav = !hdr_out.audio_md5.empty() && si.bps > 8;
                    return true;
                }
                return takio::probe_native_header(path_utf8, fmt, hdr_out);
            } catch (const std::exception &) {
                hdr_out = takio::AudioStreamHeader{};
                return false;
            }
        }

        bool is_restorable_pcm_or_flac_format(takio::AudioFormat fmt) noexcept {
            switch (fmt) {
            case takio::AudioFormat::Wav:
            case takio::AudioFormat::Flac:
            case takio::AudioFormat::Aiff:
            case takio::AudioFormat::Caf:
            case takio::AudioFormat::Au:
            case takio::AudioFormat::Wave64:
            case takio::AudioFormat::Rf64:
                return true;
            default:
                return false;
            }
        }

        struct CopyVerdict {
            bool interrupted = false;
            bool copy_damaged = false;
            bool can_restore = false; // takc writes the format of the source, and the copy holds the audio
            std::string note;
            std::string restore_cmd;
        };

        std::string quote_shell_path(const std::filesystem::path &p) {
            std::filesystem::path pref = p;
            pref.make_preferred();
            return quote_for_shell(utf8_from_path(pref));
        }

        // Whether decoding the copy of a .wav gives back the file whose MD5 is in the record.
        bool copy_gives_back_wav(const std::string &copy, takio::AudioFormat copy_fmt, const std::string &md5,
                                 int threads) {
            takio::TempWavGuard temp;
            temp.path = takio::make_unique_temp_path("_check.wav");
            try {
                int const rc = (copy_fmt == takio::AudioFormat::Takx)
                                   ? do_takx_decode(copy, temp.path, false, true, true, {}, false, threads, {}, false,
                                                    nullptr, &g_folder_interrupted)
                                   : do_decode(copy, temp.path, false, true, true, true, {}, false, {}, threads,
                                               nullptr, &g_folder_interrupted);
                return rc == 0 && whole_file_hash(path_from_utf8(temp.path)) == md5;
            } catch (const std::exception &) {
                return false;
            }
        }

        // `as_recorded` says that the source has its recorded size, modification time, and correction file. Otherwise
        // somebody may have edited it before it was damaged, and the copy does not hold that edit. `damaged_utf8` is
        // the source, or its other name when an ended restoration left only that. With `keep_source`, the command
        // writes to a new name.
        CopyVerdict inspect_copy_for_damaged_source(const std::filesystem::path &out_root, const std::string &dst_key,
                                                    const SourceState &st, const std::filesystem::path &src_fs,
                                                    const std::string &damaged_utf8, takio::AudioFormat src_fmt,
                                                    bool as_recorded, bool keep_source, int threads) {
            CopyVerdict v;
            std::string const dst_rel = st.dst_name.empty() ? dst_key : st.dst_name;
            std::filesystem::path const dst_fs = out_root / path_from_utf8(dst_rel);
            std::string const dst_utf8 = utf8_from_path(dst_fs);
            takio::AudioFormat const dst_fmt = takio::detect_format_from_path(dst_utf8);

            if (st.dst_hash.empty()) {
                v.copy_damaged = true;
                v.note = "copy MD5 is not in the record";
                return v;
            }

            std::error_code ec;
            auto const dst_status = std::filesystem::symlink_status(dst_fs, ec);
            if (ec || dst_status.type() != std::filesystem::file_type::regular) {
                v.copy_damaged = true;
                v.note = "copy is missing";
                return v;
            }
            if (is_copy(st)) {
                v.copy_damaged = whole_file_hash(dst_fs) != st.dst_hash;
                v.note = v.copy_damaged ? "copy does not have its recorded MD5"
                                        : "'" + utf8_from_path(std::filesystem::path(dst_fs).make_preferred()) +
                                              "' is an unchanged copy; put it in the place of this file yourself";
                return v;
            }
            uintmax_t const dst_sz = std::filesystem::file_size(dst_fs, ec);
            if (ec || static_cast<uint64_t>(dst_sz) != st.dst_size) {
                v.copy_damaged = true;
                v.note = "copy no longer matches its recorded size or MD5";
                return v;
            }
            std::string const actual_dst_hash = whole_file_hash(dst_fs);
            if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                v.interrupted = true;
                return v;
            }
            if (actual_dst_hash != st.dst_hash) {
                v.copy_damaged = true;
                v.note = "copy no longer matches its recorded MD5";
                return v;
            }

            takio::AudioStreamHeader dst_hdr;
            bool dst_lossy_takx = false;
            if (!probe_any_audio_header(dst_utf8, dst_fmt, dst_hdr, dst_lossy_takx)) {
                v.copy_damaged = true;
                v.note = "copy header cannot be read";
                return v;
            }
            if (dst_lossy_takx) {
                v.note = "copy is a lossy .takx and does not hold the lossless audio";
                return v;
            }

            takio::AudioStreamHeader src_hdr;
            bool src_lossy_takx = false;
            bool const have_src_hdr = probe_any_audio_header(damaged_utf8, src_fmt, src_hdr, src_lossy_takx);
            if (st.sidecar_sig == "0" && (src_fmt == takio::AudioFormat::Tak ||
                                          (src_fmt == takio::AudioFormat::Takx && (src_lossy_takx || !have_src_hdr)))) {
                std::error_code corr_ec;
                if (std::filesystem::is_regular_file(path_from_utf8(utf8_from_path(src_fs) + "c"), corr_ec) &&
                    !corr_ec) {
                    v.note = "copy was decoded with -noc (without the correction file) and does not hold the lossless "
                             "audio";
                    return v;
                }
            }
            bool const copy_is_tak_or_takx =
                (dst_fmt == takio::AudioFormat::Tak || dst_fmt == takio::AudioFormat::Takx);
            bool const same_format =
                have_src_hdr && src_hdr.sample_rate == dst_hdr.sample_rate && src_hdr.channels == dst_hdr.channels &&
                src_hdr.bits_per_sample == dst_hdr.bits_per_sample && src_hdr.is_float == dst_hdr.is_float;
            // The damage may be in the header. A .wav can be compared as a whole all the same.
            bool const proven =
                same_format || (as_recorded && src_fmt == takio::AudioFormat::Wav && copy_is_tak_or_takx &&
                                copy_gives_back_wav(dst_utf8, dst_fmt, st.src_hash, threads));
            if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                v.interrupted = true;
                return v;
            }
            if (have_src_hdr && !proven) {
                v.note = "copy has a different audio format (" + format_stream_desc(dst_hdr) + " vs " +
                         format_stream_desc(src_hdr) + ")";
                return v;
            }

            std::string const holds =
                (as_recorded ? "copy still holds the audio" : "copy holds the audio as it was at the last conversion") +
                (proven ? std::string()
                        : " (" + format_stream_desc(dst_hdr) + "; the original's format cannot be read)");
            std::string const q_copy = quote_shell_path(dst_fs);
            // Replaces the original only when nothing speaks against it; otherwise it gets a new name beside it.
            std::string const to_original = [&] {
                if (as_recorded && proven && !keep_source) {
                    return " -overwrite " + q_copy + " " + quote_shell_path(src_fs);
                }
                std::filesystem::path beside = src_fs;
                beside.replace_extension(".restored" + utf8_from_path(src_fs.extension()));
                return " " + q_copy + " " + quote_shell_path(beside);
            }();
            bool const has_corr = st.sidecar_sig.starts_with("1:");

            if (has_corr) {
                if (copy_is_tak_or_takx) {
                    std::filesystem::path flac_out = src_fs;
                    flac_out.replace_extension(".flac");
                    std::string const q_flac = quote_shell_path(flac_out);
                    v.note = holds + "; source has a correction file, decode the copy to .flac";
                    v.restore_cmd = "takc -d -f=flac " + q_copy + " " + q_flac;
                } else if (dst_fmt == takio::AudioFormat::Flac) {
                    v.note = holds + "; source has a correction file, keep the .flac copy rather "
                                     "than overwriting in place";
                } else {
                    v.note = holds + "; source has a correction file, decode or keep the .wav copy "
                                     "rather than overwriting in place (tags are not in a .wav copy)";
                }
                return v;
            }

            if (is_restorable_pcm_or_flac_format(src_fmt) && copy_is_tak_or_takx) {
                v.can_restore = true;
                v.note = holds;
                v.restore_cmd = "takc -d" + to_original;
                return v;
            }
            if (src_fmt == takio::AudioFormat::Takx &&
                (dst_fmt == takio::AudioFormat::Flac || dst_fmt == takio::AudioFormat::Wav ||
                 dst_fmt == takio::AudioFormat::Tak)) {
                v.can_restore = !src_lossy_takx;
                v.note = (dst_fmt == takio::AudioFormat::Wav) ? holds + "; tags are not in a .wav copy" : holds;
                v.restore_cmd = "takc -e -x" + to_original;
                return v;
            }
            if (src_fmt == takio::AudioFormat::Tak &&
                (dst_fmt == takio::AudioFormat::Flac || dst_fmt == takio::AudioFormat::Wav ||
                 dst_fmt == takio::AudioFormat::Takx)) {
                v.can_restore = true;
                v.note = (dst_fmt == takio::AudioFormat::Wav) ? holds + "; tags are not in a .wav copy" : holds;
                v.restore_cmd = "takc -e -tak" + to_original;
                return v;
            }
            if (copy_is_tak_or_takx) {
                std::filesystem::path flac_out = src_fs;
                flac_out.replace_extension(".flac");
                std::string const q_flac = quote_shell_path(flac_out);
                v.note = holds + "; original format cannot be written again, decode the copy to "
                                 ".flac";
                v.restore_cmd = "takc -d -f=flac " + q_copy + " " + q_flac;
                return v;
            }
            v.note = holds + "; original format cannot be written again";
            return v;
        }

        bool can_open(const std::filesystem::path &file) {
            return std::ifstream(file, std::ios::binary).is_open();
        }

        // False for tests on a file system that has them.
        bool may_link_files() {
#ifdef _WIN32
            char *text = nullptr;
            size_t len = 0;
            bool const off = _dupenv_s(&text, &len, "TAKC_TEST_NO_HARD_LINKS") == 0 && text != nullptr;
            std::free(text);
            return !off;
#else
            return std::getenv("TAKC_TEST_NO_HARD_LINKS") == nullptr;
#endif
        }

        // Renames a file, but never over another one: a second takc may have given one that name in the meantime.
        void rename_to_free_name(const std::filesystem::path &from, const std::filesystem::path &to,
                                 std::error_code &ec) {
            ec.clear();
#ifdef _WIN32
            if (!MoveFileExW(from.c_str(), to.c_str(), 0)) {
                ec.assign(static_cast<int>(GetLastError()), std::system_category());
            }
#else
#ifdef RENAME_NOREPLACE
            if (::renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) return;
            ec.assign(errno, std::generic_category());
            if (ec != std::errc::invalid_argument && ec != std::errc::function_not_supported) return;
#endif
            // Not every file system can do that in one step.
            if (is_missing(to)) {
                std::filesystem::rename(from, to, ec);
            } else {
                ec = std::make_error_code(std::errc::file_exists);
            }
#endif
        }

        struct Restoration {
            enum class Result : uint8_t { Restored, AlreadyRestored, NotRestored, Interrupted };
            Result result = Result::NotRestored;
            std::string note; // what became of the damaged file, or why nothing was replaced
            SourceState st;   // with the size, time, and MD5 of the restored file
        };

        // Writes the original anew from a copy that is as recorded, proves that it is the same, and puts it in the
        // place of the damaged file, which gets another name. `damaged_fs` is the source itself, or the other name that
        // an earlier restoration gave it; that one may have been ended before or after the restored file got its name.
        Restoration restore_original(const std::filesystem::path &src_fs, const std::filesystem::path &damaged_fs,
                                     takio::AudioFormat src_fmt, const std::filesystem::path &dst_fs,
                                     const SourceState &recorded, const FolderVerifyOptions &opts,
                                     FolderProgressReporter &progress) {
            using Result = Restoration::Result;
            Restoration r;
            r.st = recorded;
            auto const stop = [&r](Result result, std::string note) {
                r.result = result;
                r.note = std::move(note);
                return r;
            };
            auto const interrupted = [] { return g_folder_interrupted.load(std::memory_order_relaxed); };
            bool const in_place = damaged_fs == src_fs;
            std::string const damaged_utf8 = utf8_from_path(damaged_fs);
            std::string const dst_utf8 = utf8_from_path(dst_fs);
            takio::AudioFormat const dst_fmt = takio::detect_format_from_path(dst_utf8);

            std::error_code ec;
            std::filesystem::file_status const status = std::filesystem::symlink_status(damaged_fs, ec);
            if (status.type() != std::filesystem::file_type::regular) return stop(Result::NotRestored, "it is a link");
            if ((status.permissions() & std::filesystem::perms::owner_write) == std::filesystem::perms::none) {
                return stop(Result::NotRestored, "it is read-only");
            }
            // The MD5 of the whole file, or that of the audio, which the format stores in the file.
            bool const same_bytes = src_fmt != takio::AudioFormat::Flac && src_fmt != takio::AudioFormat::Tak &&
                                    src_fmt != takio::AudioFormat::Takx;
            takio::AudioStreamHeader want;
            bool lossy = false;
            if (same_bytes && recorded.src_hash.empty()) {
                return stop(Result::NotRestored, "its MD5 is not in the record");
            }
            if (!same_bytes &&
                (!probe_any_audio_header(damaged_utf8, src_fmt, want, lossy) || want.audio_md5.empty())) {
                return stop(Result::NotRestored, want.valid ? "it holds no MD5 of its audio that would prove the result"
                                                            : "its header cannot be read");
            }

            std::string const seen = in_place ? whole_file_hash(src_fs) : std::string();
            if (interrupted()) return stop(Result::Interrupted, {});

            PartialOutputFile temp;
            std::string const src_utf8 = utf8_from_path(src_fs);
            std::string const temp_utf8 =
                opts.dry_run ? takio::make_unique_temp_path("_restore") : make_sibling_temp_path(src_utf8);
            std::filesystem::path const temp_fs = path_from_utf8(temp_utf8);
            temp.track(temp_utf8);
            test_point("restore");
            bool no_tags = false;
            try {
                FolderConvertOptions how;
                configure_preset("2", how.cfg);
                how.cfg.threads = opts.threads;
                how.cfg.write_md5 = true;
                how.no_correction = true;
                FolderEntry copy;
                copy.src_fs = dst_fs;
                copy.src_utf8 = dst_utf8;
                copy.rel_utf8 = utf8_from_path(dst_fs.filename());
                copy.in_fmt = dst_fmt;
                StreamHashCapture hashes;
                hashes.direct_output = true;
                MessageCapture const capture;
                bool written = false;
                if (src_fmt == takio::AudioFormat::Tak || src_fmt == takio::AudioFormat::Takx) {
                    how.use_takx = src_fmt == takio::AudioFormat::Takx;
                    how.topts.target_is_tak233 = !how.use_takx;
                    if (dst_fmt == takio::AudioFormat::Wav) {
                        how.topts.copy_tags = false;
                        how.cfg.ape_tags = tags_in_file(damaged_utf8, src_fmt);
                        no_tags = how.cfg.ape_tags.empty();
                    }
                    written = encode_folder_file(how, copy, temp_utf8, progress, hashes);
                } else {
                    // The decoders write the whole original of a .wav copy, whichever kind of .wav it was.
                    how.decode_to = src_fmt == takio::AudioFormat::Rf64 ? takio::AudioFormat::Wav : src_fmt;
                    if (lower_extension(src_fs) == ".aifc") how.topts.out_format_hint = "aifc";
                    std::string warning;
                    written = decode_folder_file(how, copy, temp_utf8, warning, hashes, progress);
                }
                if (!written) return stop(Result::Interrupted, {});
            } catch (const std::exception &ex) {
                if (interrupted()) return stop(Result::Interrupted, {});
                return stop(Result::NotRestored, std::string("it cannot be written: ") + ex.what());
            }
            std::string const hash = whole_file_hash(temp_fs);
            if (interrupted()) return stop(Result::Interrupted, {});

            if (same_bytes) {
                if (hash != recorded.src_hash) {
                    return stop(Result::NotRestored, "the copy gives back its audio, but not the same file");
                }
            } else {
                takio::AudioStreamHeader got;
                // A .flac may leave its number of samples open.
                if (!probe_any_audio_header(temp_utf8, src_fmt, got, lossy) || got.audio_md5 != want.audio_md5 ||
                    (want.frames != 0 && got.frames != want.frames) || got.channels != want.channels ||
                    got.sample_rate != want.sample_rate || got.bits_per_sample != want.bits_per_sample ||
                    got.is_float != want.is_float) {
                    return stop(Result::NotRestored, "the audio of the copy does not have the MD5 in its header");
                }
            }
            r.st.src_hash = hash;
            r.st.src_size = static_cast<uint64_t>(std::filesystem::file_size(temp_fs, ec));
            r.st.sample_hash = sample_source_hash(temp_fs, r.st.src_size);

            // Something else has the name now; is it the file that takc writes?
            auto const stop_as_changed = [&](std::string note) {
                if (whole_file_hash(src_fs) == hash && read_mtime_ticks(src_fs, r.st.src_mtime_ticks)) {
                    return stop(Result::AlreadyRestored, {});
                }
                return stop(interrupted() ? Result::Interrupted : Result::NotRestored, std::move(note));
            };
            if (!in_place && !is_missing(src_fs)) return stop_as_changed("it was changed since");
            std::string const tags_note = no_tags ? "; without tags, which are not in a .wav copy" : "";
            if (opts.dry_run) return stop(Result::Restored, tags_note);

            std::filesystem::permissions(temp_fs, status.permissions(), ec);
            if (!read_mtime_ticks(temp_fs, r.st.src_mtime_ticks)) {
                return stop(Result::NotRestored, "the time of the new file cannot be read");
            }
            std::filesystem::path kept = damaged_fs;
            bool named_here = false;
            bool two_names = false;
            std::string identity;
            auto const put_back = [&] {
                if (two_names) {
                    std::filesystem::remove(kept, ec);
                } else {
                    rename_to_free_name(kept, src_fs, ec);
                }
            };
            if (in_place) {
                identity = file_identity(src_fs);
                if (identity.empty() || !source_is_as_recorded(src_fs, src_fmt, recorded) ||
                    whole_file_hash(src_fs) != seen || (!seen.empty() && seen == recorded.src_hash)) {
                    return stop_as_changed("it changed while takc read it");
                }
                int n = 1;
                while (n < kDamagedNames && !is_missing(damaged_name(src_fs, n)) &&
                       file_identity(damaged_name(src_fs, n)) != identity) {
                    ++n;
                }
                kept = damaged_name(src_fs, n);
                two_names = !is_missing(kept);
                if (two_names && file_identity(kept) != identity) {
                    return stop(Result::NotRestored, "there are too many damaged files beside it");
                }
                if (!two_names) {
                    test_point("keep");
                    ec = std::make_error_code(std::errc::not_supported);
                    if (may_link_files()) std::filesystem::create_hard_link(src_fs, kept, ec);
                    two_names = !ec;
                    if (!two_names) rename_to_free_name(src_fs, kept, ec);
                    named_here = !ec;
                    // A second takc may be at the same original: the damaged file can have both names now, or its own
                    // is that of the restored one already.
                    if (named_here && file_identity(kept) != identity) {
                        put_back();
                        return stop_as_changed("it changed while takc read it");
                    }
                    if (!named_here) {
                        if (file_identity(src_fs) != identity) return stop_as_changed("it changed while takc read it");
                        two_names = file_identity(kept) == identity;
                        if (!two_names) return stop(Result::NotRestored, "it cannot be renamed: " + ec.message());
                    }
                    test_point("kept");
                }
            }
            // Only the damaged file is replaced, and that one has its other name already.
            std::string const taken =
                "another file has its name now; the damaged one is '" + utf8_from_path(kept.filename()) + "'";
            if (two_names && file_identity(src_fs) == identity) {
                std::filesystem::rename(temp_fs, src_fs, ec);
            } else {
                rename_to_free_name(temp_fs, src_fs, ec);
                if (ec && !is_missing(src_fs)) return stop_as_changed(taken);
            }
            if (ec) {
                if (named_here && (!two_names || file_identity(src_fs) == identity)) put_back();
                return stop(Result::NotRestored, "it cannot be replaced; it may be in use");
            }
            temp.keep();
            test_point("restored");
            return stop(Result::Restored,
                        "; the damaged file is now '" + utf8_from_path(kept.filename()) + "'" + tags_note);
        }

        // Runs the built-in whole-file integrity check for .flac, .tak, or .takx.
        // Returns true if the format's own checks pass, false if they fail (with `fail_reason` set).
        bool verify_source_own_checks(const std::string &src_utf8, takio::AudioFormat src_fmt, const SourceState &st,
                                      int threads, std::string &fail_reason) {
            fail_reason.clear();
            bool const no_corr = (st.sidecar_sig == "0");
            bool const req_corr = st.sidecar_sig.starts_with("1:");
            try {
                if (src_fmt == takio::AudioFormat::Flac) {
                    takio::verify_flac_file(src_utf8, &g_folder_interrupted);
                    return true;
                }
                if (src_fmt == takio::AudioFormat::Takx) {
                    takx::TakxDecodeOptions vopts;
                    vopts.verify_only = true;
                    vopts.verify_md5 = true;
                    vopts.threads = threads;
                    vopts.ignore_correction = no_corr;
                    vopts.require_correction = req_corr;
                    vopts.progress = [](uint64_t, uint64_t) {
                        if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                            throw std::runtime_error("interrupted");
                        }
                    };
                    (void)takx::TakxCodec::decode_file(src_utf8, {}, vopts);
                    return true;
                }
                if (src_fmt == takio::AudioFormat::Tak) {
                    std::string warning;
                    MessageCapture const capture;
                    if (do_decode(src_utf8, {}, /*test_only=*/true, /*check_md5=*/true, /*quiet=*/true, no_corr, {},
                                  req_corr, {}, threads, &warning, &g_folder_interrupted) != 0) {
                        fail_reason = "TAK check failed";
                        return false;
                    }
                    return true;
                }
            } catch (const std::exception &ex) {
                fail_reason = ex.what();
                return false;
            }
            return false;
        }

        // Decodes a file with the checks of its format, and throws when one of them fails. `sidecar_sig` is that of
        // SourceState; a copy has "0". Returns the name of the .wav file: `temp`, or the file itself when it is one.
        // `warning` receives a line about parts of a .tak or .takx file that are ignored or missing.
        std::string decode_to_wav(const std::string &path, takio::AudioFormat fmt, const std::string &sidecar_sig,
                                  int threads, takio::TempWavGuard &temp, std::string *warning_out = nullptr) {
            bool const no_corr = sidecar_sig == "0";
            bool const req_corr = sidecar_sig.starts_with("1:");
            std::string wav;
            std::string warning;
            MessageCapture const capture;
            if (fmt == takio::AudioFormat::Takx || fmt == takio::AudioFormat::Tak) {
                temp.path = takio::make_unique_temp_path("_compare.wav");
                wav = temp.path;
                int const rc = (fmt == takio::AudioFormat::Takx)
                                   ? do_takx_decode(path, wav, false, true, no_corr, {}, req_corr, threads, {}, false,
                                                    &warning, &g_folder_interrupted)
                                   : do_decode(path, wav, false, true, true, no_corr, {}, req_corr, {}, threads,
                                               &warning, &g_folder_interrupted);
                if (rc != 0) throw std::runtime_error("format check failed");
                if (warning_out != nullptr) *warning_out = warning;
            } else {
                std::vector<std::string> warnings;
                takio::TranscodeOptions topts;
                topts.copy_tags = false;
                topts.warnings = &warnings;
                topts.cancel = &g_folder_interrupted;
                bool is_wav = false;
                std::map<std::string, std::string> tags;
                takio::decode_foreign_to_wav(path, topts, temp, wav, is_wav, tags);
            }
            return wav;
        }

        takio::WavSamples decode_samples(const std::string &path, takio::AudioFormat fmt,
                                         const std::string &sidecar_sig, int threads) {
            takio::TempWavGuard temp;
            return takio::read_wav_samples(decode_to_wav(path, fmt, sidecar_sig, threads, temp));
        }

        bool holds_tags_beside_audio(takio::AudioFormat fmt) noexcept {
            return fmt == takio::AudioFormat::Flac || fmt == takio::AudioFormat::Takx || fmt == takio::AudioFormat::Tak;
        }

        // Copies `is` up to `end` bytes.
        void copy_bytes(std::istream &is, std::ostream &os, uint64_t end) {
            std::vector<char> buf(1u << 20);
            is.seekg(0, std::ios::beg);
            while (end > 0u && is && os) {
                is.read(buf.data(), static_cast<std::streamsize>(std::min<uint64_t>(end, buf.size())));
                os.write(buf.data(), is.gcount());
                end -= static_cast<uint64_t>(is.gcount());
            }
            if (end > 0u) throw std::runtime_error("cannot copy the audio");
        }

        void copy_takx_with_tags(std::istream &is, std::ostream &os, const std::map<std::string, std::string> &tags) {
            takx_decoder_callbacks in{};
            in.user_data = &is;
            in.read = [](void *user, void *dst, size_t size) -> int64_t {
                auto &stream = *static_cast<std::istream *>(user);
                stream.read(static_cast<char *>(dst), static_cast<std::streamsize>(size));
                return stream.bad() ? -1 : static_cast<int64_t>(stream.gcount());
            };
            takx_encoder_callbacks out{};
            out.user_data = &os;
            out.write = [](void *user, const void *src, size_t size) -> int64_t {
                auto &stream = *static_cast<std::ostream *>(user);
                stream.write(static_cast<const char *>(src), static_cast<std::streamsize>(size));
                return stream ? static_cast<int64_t>(size) : -1;
            };
            std::vector<takx_tag_sized> list;
            list.reserve(tags.size());
            for (const auto &[key, value] : tags) {
                list.push_back({key.data(), key.size(), value.data(), value.size()});
            }
            takx_status const status = takx_rewrite_tags_sized(&in, &out, list.data(), list.size());
            if (status != TAKX_OK) throw std::runtime_error(takx_status_string(status));
        }

        // Writes a copy of a file that takc made, with `tags` instead of its own. The audio is copied as it is.
        void write_with_tags(const std::string &path, takio::AudioFormat fmt, const std::string &out_path,
                             const std::map<std::string, std::string> &tags) {
            if (fmt == takio::AudioFormat::Flac) {
                takio::write_flac_with_tags(path, out_path, tags);
                return;
            }
            std::ifstream is(path_from_utf8(path), std::ios::binary);
            std::ofstream os(path_from_utf8(out_path), std::ios::binary | std::ios::trunc);
            if (!is || !os) throw std::runtime_error("cannot open a file");
            if (fmt == takio::AudioFormat::Takx) {
                copy_takx_with_tags(is, os, tags);
            } else {
                uint64_t const tag_size = takenc::ApeTagReader::size_at_end(is);
                is.seekg(0, std::ios::end);
                copy_bytes(is, os, static_cast<uint64_t>(is.tellg()) - tag_size);
                takenc::ApeTagWriter ape;
                for (const auto &[key, value] : tags) ape.add_item(key, value);
                std::vector<uint8_t> const block = tags.empty() ? std::vector<uint8_t>() : ape.generate();
                os.write(reinterpret_cast<const char *>(block.data()), static_cast<std::streamsize>(block.size()));
            }
            os.close();
            if (!os) throw std::runtime_error("cannot write a file");
        }

        // Whether the output of a changed source would differ only in its tags, as far as the headers of both tell.
        // retag_copy() finds out whether that is so. `pcm_bytes` receives the size of the audio in memory.
        bool only_tags_may_be_new(const FolderRun &run, const FolderEntry &e, const SourceState &known,
                                  uint64_t &pcm_bytes) {
            const FolderConvertOptions &opts = run.opts;
            takio::AudioFormat const dst_fmt = takio::detect_format_from_path(e.dest_utf8);
            if (known.dst_hash.empty() || known.cfg_hash != run.cfg_hash || known.src_rel_key != e.rel_src_key ||
                known.sidecar_sig != e.sidecar_sig || (e.sidecar_sig != "0" && e.sidecar_sig != "none") ||
                !e.have_src_mtime || !holds_tags_beside_audio(e.in_fmt) || !holds_tags_beside_audio(dst_fmt) ||
                opts.cfg.lossy_quality >= 0 || opts.topts.target_pcm_bits != 0 || opts.topts.raw_spec.valid ||
                opts.topts.backend == takio::BackendPref::FFmpeg) {
                return false;
            }
            takio::AudioStreamHeader src;
            takio::AudioStreamHeader dst;
            bool src_is_lossy = false;
            bool dst_is_lossy = false;
            if (!probe_any_audio_header(e.src_utf8, e.in_fmt, src, src_is_lossy) ||
                !probe_any_audio_header(e.dest_utf8, dst_fmt, dst, dst_is_lossy) || dst_is_lossy ||
                format_stream_desc(src) != format_stream_desc(dst) ||
                (src.md5_as_wav && dst.md5_as_wav && src.audio_md5 != dst.audio_md5)) {
                return false;
            }
            pcm_bytes = std::max(
                takio::widest_pcm_bytes(std::max(src.frames, dst.frames) * src.channels, src.bits_per_sample, 0),
                e.src_size);
            return true;
        }

        // The samples of an output; it is decoded only when its header does not name their MD5.
        takio::WavSamples samples_of_copy(const std::string &path, takio::AudioFormat fmt, int threads) {
            takio::WavSamples out;
            bool is_lossy = false;
            if (probe_any_audio_header(path, fmt, out.format, is_lossy) && out.format.md5_as_wav) {
                out.frames = out.format.frames;
                out.md5 = out.format.audio_md5;
                return out;
            }
            if (fmt == takio::AudioFormat::Flac) {
                takio::TranscodeOptions how;
                how.copy_tags = false;
                how.cancel = &g_folder_interrupted;
                std::map<std::string, std::string> tags;
                return takio::read_flac_samples(path, how, tags);
            }
            return decode_samples(path, fmt, "0", threads);
        }

        // Decodes a changed source once. When its audio is that of the existing output, writes that output with the
        // tags that a new conversion would give it to `tmp_dest`. In any doubt, `retagged` is false in the result: then
        // the source has to be converted, which also tells what is wrong with it.
        ConvertedFile retag_copy(const FolderConvertOptions &opts, const FolderEntry &e, const std::string &copy_hash,
                                 const std::string &tmp_dest) {
            bool const decoding = opts.decode_to != takio::AudioFormat::Unknown;
            takio::AudioFormat const dst_fmt = takio::detect_format_from_path(e.dest_utf8);
            int const threads = opts.cfg.threads;
            std::string &messages = *g_collected_messages;
            try {
                ConvertedFile out;
                out.source_sample = sample_source_hash(e.src_fs, e.src_size);
                out.source_hash = source_hash(e);

                takio::WavSamples now;
                std::map<std::string, std::string> source_tags;
                std::vector<std::string> warnings;
                if (e.in_fmt == takio::AudioFormat::Flac) {
                    takio::TranscodeOptions how = opts.topts;
                    how.warnings = &warnings;
                    how.cancel = &g_folder_interrupted;
                    now = takio::read_flac_samples(e.src_utf8, how, source_tags);
                } else {
                    // Other chunks of a .wav file are in both or in none.
                    takio::TempWavGuard source_temp;
                    std::string warning;
                    decode_to_wav(e.src_utf8, e.in_fmt, e.sidecar_sig, threads, source_temp, &warning);
                    if (!warning.empty()) return {};
                    now = takio::read_wav_samples(source_temp.path);
                    if (!decoding && (has_wave_chunks(e.src_utf8, e.in_fmt) || has_wave_chunks(e.dest_utf8, dst_fmt))) {
                        takio::TempWavGuard copy_temp;
                        decode_to_wav(e.dest_utf8, dst_fmt, "0", threads, copy_temp);
                        if (whole_file_hash(path_from_utf8(source_temp.path)) !=
                            whole_file_hash(path_from_utf8(copy_temp.path))) {
                            return {};
                        }
                    }
                    if (opts.topts.copy_tags) source_tags = tags_in_file(e.src_utf8, e.in_fmt);
                }
                takio::WavSamples const before = samples_of_copy(e.dest_utf8, dst_fmt, threads);
                if (format_stream_desc(now.format) != format_stream_desc(before.format) ||
                    now.frames != before.frames || now.md5 != before.md5 || whole_file_hash(e.dest_fs) != copy_hash ||
                    g_folder_interrupted.load(std::memory_order_relaxed)) {
                    return {};
                }

                std::map<std::string, std::string> tags = opts.cfg.ape_tags;
                merge_extracted_tags(tags, source_tags);
                write_with_tags(e.dest_utf8, dst_fmt, tmp_dest, tags);
                SourceState as_copy;
                as_copy.sidecar_sig = "0";
                std::string why;
                std::error_code ec;
                out.size = static_cast<uint64_t>(std::filesystem::file_size(path_from_utf8(tmp_dest), ec));
                out.hash = whole_file_hash(path_from_utf8(tmp_dest));
                if (ec || out.hash.empty() || !verify_source_own_checks(tmp_dest, dst_fmt, as_copy, threads, why)) {
                    messages.clear();
                    return {};
                }
                for (const auto &warning : warnings) out.messages += warning + '\n';
                out.complete = true;
                out.retagged = true;
                return out;
            } catch (const std::exception &) {
                messages.clear();
                return {};
            }
        }

        // 0:12.345
        std::string format_time(uint64_t frame, uint32_t sample_rate) {
            uint64_t const ms = frame / sample_rate * 1000u + frame % sample_rate * 1000u / sample_rate;
            std::string const rest = std::to_string(100000u + ms % 60000u);
            return std::to_string(ms / 60000u) + ':' + rest.substr(1u, 2u) + '.' + rest.substr(3u);
        }

        // Whether an encoder takes a .wav file as it is, as far as its header tells.
        bool is_taken_as_it_is(const std::filesystem::path &wav, bool ignore_header_size) {
            auto const takes = [&](auto const &check) {
                std::ifstream file(wav, std::ios::binary);
                try {
                    check(file);
                    return true;
                } catch (const std::exception &) {
                    return false;
                }
            };
            return takes([&](std::istream &is) {
                       takx::TakxConfig cfg;
                       cfg.ignore_header_size = ignore_header_size;
                       takx::TakxCodec::check_wav_input(is, std::filesystem::file_size(wav), cfg);
                   }) ||
                   takes([&](std::istream &is) {
                       takenc::EncoderConfig cfg;
                       cfg.ignore_header_size = ignore_header_size;
                       cfg.lossy_quality = 0; // so that it takes floating-point samples
                       takenc::Encoder::check_wav_input(is, cfg);
                   });
        }

        AudioChange compare_changed_audio(const std::filesystem::path &src_fs, takio::AudioFormat src_fmt,
                                          const std::filesystem::path &dst_fs, const SourceState &recorded, int threads,
                                          bool ignore_header_size, std::optional<bool> lossy) {
            // Damage lies within a sector or a cluster; an edit is seldom so small. In a short file, a change of
            // everything is an edit all the same.
            constexpr uint64_t kOneSpot = 64u << 10;
            AudioChange change;
            std::error_code ec;
            if (lossy.value_or(false) || !is_restorable_pcm_or_flac_format(src_fmt) ||
                src_fmt == takio::AudioFormat::Flac || std::filesystem::file_size(src_fs, ec) != recorded.src_size ||
                ec || std::filesystem::symlink_status(dst_fs, ec).type() != std::filesystem::file_type::regular ||
                std::filesystem::file_size(dst_fs, ec) != recorded.dst_size || ec || recorded.dst_hash.empty() ||
                whole_file_hash(dst_fs) != recorded.dst_hash) {
                return change;
            }
            std::string const src_utf8 = utf8_from_path(src_fs);
            std::string const dst_utf8 = utf8_from_path(dst_fs);
            takio::AudioFormat const dst_fmt = takio::detect_format_from_path(dst_utf8);
            takio::TempWavGuard copy_temp;
            takio::TempWavGuard original_temp;
            std::string copy;
            std::string original;
            takio::WavDifference d;
            bool other_width = false; // the copy was made with --pcm-bits
            auto const is_one_spot = [](const takio::WavDifference &diff) {
                uint64_t const frame = static_cast<uint64_t>(diff.a.channels) * diff.a.bits_per_sample / 8u;
                return diff.spread < kOneSpot && diff.spread * 2u <= diff.a.frames * frame;
            };
            try {
                if (dst_fmt == takio::AudioFormat::Takx && takx::TakxCodec::inspect_file(dst_utf8).is_lossy) {
                    return change;
                }
                copy = decode_to_wav(dst_utf8, dst_fmt, "0", threads, copy_temp);
            } catch (const std::exception &) {
                return change;
            }
            try {
                original = decode_to_wav(src_utf8, src_fmt, "0", threads, original_temp);
                d = takio::compare_wav_samples(original, copy, &g_folder_interrupted, nullptr, ignore_header_size);
                takio::WavEncoding const says{d.a.bits_per_sample, d.a.is_float};
                if (!d.b.is_float && says != takio::WavEncoding{d.b.bits_per_sample, false}) {
                    takio::WavDifference const as_converted =
                        takio::compare_wav_samples(original, copy, &g_folder_interrupted, &says, ignore_header_size);
                    // Otherwise only the header of the original differs, which is damage.
                    if (is_one_spot(as_converted) || !is_one_spot(d)) {
                        d = as_converted;
                        other_width = d.a.channels == d.b.channels && d.a.sample_rate == d.b.sample_rate &&
                                      d.a.frames == d.b.frames;
                    }
                }
                // A damaged header can say the wrong width. The right one gives as many samples as the copy has, and
                // the same sound. Silence proves nothing: read as another width, faint noise can be silence, too.
                uint64_t const bytes = d.a.frames * d.a.channels * (d.a.bits_per_sample / 8u);
                for (auto const &is :
                     {takio::WavEncoding{8u, false}, takio::WavEncoding{16u, false}, takio::WavEncoding{24u, false},
                      takio::WavEncoding{32u, false}, takio::WavEncoding{32u, true}, takio::WavEncoding{64u, true}}) {
                    if (is_one_spot(d) || d.b.is_float) break;
                    if (is == says || bytes != d.b.frames * d.b.channels * (is.bits / 8u)) continue;
                    takio::WavDifference const as_converted = takio::compare_wav_samples(
                        original, copy, &g_folder_interrupted, &is, ignore_header_size, kOneSpot);
                    if (!is_one_spot(as_converted) || as_converted.same <= as_converted.frames) continue;
                    d = as_converted;
                    other_width = false;
                }
            } catch (const takio::FfmpegMissing &) {
                return change;
            } catch (const std::exception &ex) {
                change.kind = AudioChange::Kind::OneSpot;
                change.text = std::string("it cannot be read any more (") + ex.what() + ")";
                return change;
            }
            std::string const now = format_stream_desc(d.a);
            std::string const before = format_stream_desc(d.b);
            std::string const with_ihs = " (made with -ihs? Then give -ihs here, too)";
            if ((now != before || d.a.frames != d.b.frames) && !other_width) {
                change.text = "it has " + std::to_string(d.a.frames) + " samples of " + now + ", and its copy " +
                              std::to_string(d.b.frames) + " of " + before;
                if (d.a_goes_on) change.text += with_ihs;
            } else if (d.a_is_short) {
                change.text = "its header gives more audio than there is" + with_ihs;
            } else if (d.a_misfits ||
                       (original == src_utf8 && !other_width && !is_taken_as_it_is(src_fs, ignore_header_size))) {
                change.text = "its header is damaged";
            } else if (other_width && src_fmt == takio::AudioFormat::Aiff && !takio::aiff_header_fits_audio(src_utf8)) {
                change.text = "its header gives another amount of audio than there is";
            }
            bool const same_header = change.text.empty();
            if (!same_header) change.text += d.frames == 0u ? ", although no sample differs" : "; ";
            if (d.frames != 0u) {
                change.text += std::to_string(d.frames) + " of " + std::to_string(d.a.frames) + " samples differ, ";
                std::string const first = format_time(d.first, d.a.sample_rate);
                std::string const last = format_time(d.last, d.a.sample_rate);
                change.text += first == last ? "at " + first : "from " + first + " to " + last;
            }
            // The file is as large as before. A program that writes another format seldom gets the same size, but
            // damage to a header always does.
            if (!is_one_spot(d) && same_header) {
                change.kind = AudioChange::Kind::Edited;
            } else {
                change.kind = same_header && d.frames == 0u ? AudioChange::Kind::SameAudio : AudioChange::Kind::OneSpot;
            }
            if (change.kind == AudioChange::Kind::OneSpot && d.frames != 0u && dst_fmt == takio::AudioFormat::Tak &&
                !lossy && !copy_gives_back_wav(dst_utf8, dst_fmt, recorded.src_hash, threads)) {
                change.text += " (made with -lossy? Then this is what it lost)";
            }
            return change;
        }

        // Size and time of an original and of its correction file; empty when they cannot be read.
        std::string source_facts(const std::filesystem::path &src_fs, const std::string &sidecar_sig) {
            std::error_code ec;
            uintmax_t const size = std::filesystem::file_size(src_fs, ec);
            long long ticks = 0;
            if (ec || !read_mtime_ticks(src_fs, ticks)) return {};
            return std::to_string(size) + ':' + std::to_string(ticks) + ':' + sidecar_sig;
        }

        // Takes the MD5s of the next originals on several threads, while the loop is at an earlier one. Only one of
        // them reads at a time: a hard disk is slower when it serves several files at once.
        class HashesAhead {
          public:
            struct Original {
                std::string facts; // source_facts() before it was read
                std::string hash;
            };
            // Gives the original with that number, or nothing when its MD5 is not needed.
            using Hash = std::function<Original(size_t, std::mutex &reading, const std::atomic<bool> &stop)>;

            HashesAhead(size_t count, size_t threads, Hash hash) : hash_(std::move(hash)) {
                size_t const at_once = std::min({count, threads, kMostThreads});
                if (at_once < 2u) return;
                originals_.resize(count);
                window_ = 2u * at_once;
                pool_ = std::make_unique<takx::WorkerPool>(at_once, window_);
            }
            HashesAhead(const HashesAhead &) = delete;
            HashesAhead &operator=(const HashesAhead &) = delete;
            ~HashesAhead() { stop_ = true; }

            // Empty when it was not taken ahead, or when the files have changed since.
            std::string take(size_t index, const std::string &facts) {
                if (index >= originals_.size() || !originals_[index].valid()) return {};
                try {
                    Original const original = originals_[index].get();
                    return original.facts == facts ? original.hash : std::string();
                } catch (const std::exception &) {
                    return {};
                }
            }

            void go_on_from(size_t index) {
                for (; next_ < originals_.size() && next_ < index + window_; ++next_) {
                    originals_[next_] = pool_->submit([this, i = next_] { return hash_(i, reading_, stop_); });
                }
            }

            // Until no file is open here: Windows does not rename one that is.
            void wait() const {
                for (const auto &original : originals_) {
                    if (original.valid()) original.wait();
                }
            }

          private:
            static constexpr size_t kMostThreads = 8u;
            Hash hash_;
            std::mutex reading_;
            std::atomic<bool> stop_{false};
            std::vector<std::future<Original>> originals_;
            size_t next_ = 0u;
            size_t window_ = 0u;
            std::unique_ptr<takx::WorkerPool> pool_; // last, so that its threads end first
        };

        // What --record finds out about an original without an MD5 in the record.
        struct Comparison {
            enum class Result : uint8_t { Same, Differs, Damaged, BothDamaged, LossyCopy, NotCompared };
            Result result = Result::NotCompared;
            std::string why;
            SourceState st; // with the MD5s of both; when the original is damaged, with that of the copy
        };

        // Compares only files that are as they were when the original was converted: tags that were changed since are
        // not in the copy, and a copy that was changed since is not takc's to move or delete.
        Comparison compare_with_copy(const std::filesystem::path &src_fs, const std::filesystem::path &dst_fs,
                                     const SourceState &recorded, int threads) {
            Comparison c;
            c.st = recorded;
            auto const not_compared = [&c](std::string why) {
                c.result = Comparison::Result::NotCompared;
                c.why = std::move(why);
                return c;
            };
            std::string const src_utf8 = utf8_from_path(src_fs);
            std::string const dst_utf8 = utf8_from_path(dst_fs);
            takio::AudioFormat const src_fmt = source_format(src_utf8);
            takio::AudioFormat const dst_fmt = takio::detect_format_from_path(dst_utf8);

            if (src_fmt == takio::AudioFormat::Raw || src_fmt == takio::AudioFormat::Ulaw ||
                src_fmt == takio::AudioFormat::Alaw) {
                return not_compared("a file without a header");
            }
            if (!source_is_as_recorded(src_fs, src_fmt, recorded)) {
                return not_compared("its date, size, or correction file is not the recorded one; convert it again");
            }
            std::error_code ec;
            if (std::filesystem::symlink_status(dst_fs, ec).type() != std::filesystem::file_type::regular) {
                return not_compared("its copy is missing");
            }
            if (std::filesystem::file_size(dst_fs, ec) != recorded.dst_size || ec) {
                return not_compared("its copy was changed after takc wrote it");
            }
            std::string const dst_hash = whole_file_hash(dst_fs);
            if (!recorded.dst_hash.empty() && recorded.dst_hash != dst_hash) {
                return not_compared("its copy was changed after takc wrote it");
            }

            takio::WavSamples copy;
            std::string copy_error;
            try {
                if (dst_fmt == takio::AudioFormat::Takx && takx::TakxCodec::inspect_file(dst_utf8).is_lossy) {
                    c.result = Comparison::Result::LossyCopy;
                    return c;
                }
                copy = decode_samples(dst_utf8, dst_fmt, "0", threads);
                c.st.dst_hash = dst_hash;
            } catch (const std::exception &ex) {
                copy_error = ex.what();
            }
            if (g_folder_interrupted.load(std::memory_order_relaxed)) return c;

            takio::WavSamples original;
            try {
                original = decode_samples(src_utf8, src_fmt, recorded.sidecar_sig, threads);
            } catch (const takio::FfmpegMissing &ex) {
                return not_compared(ex.what());
            } catch (const std::exception &ex) {
                c.result = copy_error.empty() ? Comparison::Result::Damaged : Comparison::Result::BothDamaged;
                c.why = ex.what();
                if (!copy_error.empty()) c.why += "; the copy is damaged too: " + copy_error;
                return c;
            }
            c.st.src_hash =
                whole_file_hash(src_fs, recorded.sidecar_sig.starts_with("1:") ? path_from_utf8(src_utf8 + "c")
                                                                               : std::filesystem::path());
            if (c.st.src_hash.empty() || !source_is_as_recorded(src_fs, src_fmt, recorded)) {
                return not_compared("it changed while it was read");
            }
            c.result = Comparison::Result::Differs;
            if (!copy_error.empty()) {
                c.why = "the copy is damaged: " + copy_error;
            } else if (std::string const a = format_stream_desc(original.format), b = format_stream_desc(copy.format);
                       a != b) {
                c.why = a + ", and the copy " + b;
            } else if (original.frames != copy.frames) {
                c.why = std::to_string(original.frames) + " samples, and the copy " + std::to_string(copy.frames);
            } else if (original.md5 != copy.md5) {
                c.why = "other samples";
            } else {
                c.result = Comparison::Result::Same;
            }
            return c;
        }

    } // namespace

    int do_folder_verify_source(const FolderVerifyOptions &opts) {
        std::filesystem::path const out_root = path_from_utf8(opts.input_dir);
        std::error_code ec;
        if (!std::filesystem::exists(out_root, ec) || !std::filesystem::is_directory(out_root, ec)) {
            std::cerr << "Error: library folder '" << opts.input_dir << "' does not exist or is not a directory.\n";
            return 1;
        }
        std::filesystem::path const in_root = path_from_utf8(opts.source_dir);
        if (!std::filesystem::exists(in_root, ec) || !std::filesystem::is_directory(in_root, ec)) {
            std::cerr << "Error: source folder '" << opts.source_dir << "' does not exist or is not a directory.\n";
            return 1;
        }

        std::filesystem::path const in_canon = std::filesystem::weakly_canonical(in_root, ec);
        std::filesystem::path const in_base = ec ? in_root.lexically_normal() : in_canon;
        ec.clear();
        std::filesystem::path const out_canon = std::filesystem::weakly_canonical(out_root, ec);
        std::filesystem::path const out_base = ec ? out_root.lexically_normal() : out_canon;
        ec.clear();

        std::string const in_ident = file_identity(in_root);
        bool const in_place = (out_base == in_base) || (!in_ident.empty() && file_identity(out_root) == in_ident);
        bool const out_nested_in_in = (out_base != in_base) && is_path_within(out_base, in_base);

        std::filesystem::path const record_path = out_root / ".takc_state.tsv";
        FolderRecord record = load_folder_record(record_path);
        if (!record.usable || record.damaged) {
            std::cerr << "Error: no usable record found at '" << utf8_from_path(record_path)
                      << "' (missing, damaged, or written by another version of takc).\n";
            return 1;
        }
        // Recover outputs that an interrupted run renamed without writing the final entry line.
        for (auto &[key, st] : record.begun) {
            std::filesystem::path const file = out_root / path_from_utf8(st.dst_name);
            if (std::filesystem::symlink_status(file, ec).type() == std::filesystem::file_type::regular &&
                std::filesystem::file_size(file, ec) == st.dst_size && whole_file_hash(file) == st.dst_hash) {
                record.outputs[key] = std::move(st);
            }
        }
        if (record.outputs.empty()) {
            std::cerr << "Error: record '" << utf8_from_path(record_path) << "' contains no recorded conversions.\n";
            return 1;
        }

        struct DiskFile {
            std::filesystem::path path;
            std::string utf8;
            std::string rel_name;
            std::string rel_key;
            takio::AudioFormat fmt = takio::AudioFormat::Unknown;
            uint64_t size = 0;
        };

        std::vector<DiskFile> disk_files;
        std::unordered_set<std::string> disk_file_keys;
        std::vector<FolderFailure> scan_failures;
        scan_directory_tree(in_root, out_nested_in_in ? &out_base : nullptr, scan_failures,
                            [&](const std::filesystem::path &cur) {
                                std::string const fname = utf8_from_path(cur.filename());
                                if (is_temp_artifact_name(fname)) return;
                                std::filesystem::path const rel = cur.lexically_relative(in_root);
                                std::string const rel_key = normalize_collision_key(rel);
                                disk_file_keys.insert(rel_key);

                                std::string const cur_utf8 = utf8_from_path(cur);
                                takio::AudioFormat const fmt = takio::detect_format_from_path(cur_utf8);
                                std::error_code sz_ec;
                                uintmax_t const sz = std::filesystem::file_size(cur, sz_ec);
                                DiskFile df;
                                df.path = cur;
                                df.utf8 = cur_utf8;
                                df.rel_name = recorded_name(rel);
                                df.rel_key = rel_key;
                                df.fmt = fmt;
                                df.size = sz_ec ? 0u : static_cast<uint64_t>(sz);
                                disk_files.push_back(std::move(df));
                            });
        std::sort(disk_files.begin(), disk_files.end(),
                  [](const DiskFile &a, const DiskFile &b) { return a.rel_name < b.rel_name; });

        struct RecordedSource {
            std::string dst_key;
            SourceState st;
            std::string src_rel; // relative path with '/'
        };

        std::string const root_id = input_root_id(in_base);
        std::vector<RecordedSource> selected;
        for (const auto &[dst_key, st] : record.outputs) {
            if (st.root_id == root_id) {
                selected.push_back({dst_key, st, st.src_name.empty() ? st.src_rel_key : st.src_name});
            }
        }

        bool moved_root_fallback = false;
        if (selected.empty()) {
            // The source folder was moved: use the lines whose source exists in `in_root`.
            std::unordered_map<std::string, RecordedSource> by_src;
            std::vector<std::string> keys;
            keys.reserve(record.outputs.size());
            for (const auto &[k, v] : record.outputs) {
                (void)v;
                keys.push_back(k);
            }
            std::sort(keys.begin(), keys.end());
            for (const auto &dst_key : keys) {
                const SourceState &st = record.outputs.at(dst_key);
                std::string const src_rel = st.src_name.empty() ? st.src_rel_key : st.src_name;
                std::filesystem::path const src_fs = in_root / path_from_utf8(src_rel);
                if (!disk_file_keys.contains(st.src_rel_key) && is_missing(src_fs)) continue;
                auto const it = by_src.find(st.src_rel_key);
                if (it == by_src.end()) {
                    by_src.emplace(st.src_rel_key, RecordedSource{dst_key, st, src_rel});
                } else {
                    std::error_code sz_ec;
                    uintmax_t const cur_sz = std::filesystem::file_size(src_fs, sz_ec);
                    if (!sz_ec && static_cast<uint64_t>(cur_sz) == st.src_size && !st.sample_hash.empty() &&
                        sample_source_hash(src_fs, st.src_size) == st.sample_hash) {
                        it->second = RecordedSource{dst_key, st, src_rel};
                    }
                }
            }
            if (by_src.empty()) {
                std::cerr << "Error: no recorded source in '" << opts.input_dir << "' matches '" << opts.source_dir
                          << "'.\n";
                return 1;
            }
            moved_root_fallback = true;
            selected.reserve(by_src.size());
            for (auto &[k, v] : by_src) {
                (void)k;
                selected.push_back(std::move(v));
            }
        }

        std::sort(selected.begin(), selected.end(),
                  [](const RecordedSource &a, const RecordedSource &b) { return a.src_rel < b.src_rel; });

        // Infer conversion direction from recorded outputs so "new" files only count supported audio sources.
        size_t n_copies = 0u;
        size_t n_out_flac = 0u;
        size_t n_out_wav = 0u;
        size_t n_out_tak = 0u;
        size_t n_out_takx = 0u;
        for (const auto &rec : selected) {
            if (is_copy(rec.st)) {
                ++n_copies;
                continue;
            }
            takio::AudioFormat const dfmt =
                takio::detect_format_from_path(rec.st.dst_name.empty() ? rec.dst_key : rec.st.dst_name);
            if (dfmt == takio::AudioFormat::Flac)
                ++n_out_flac;
            else if (dfmt == takio::AudioFormat::Wav)
                ++n_out_wav;
            else if (dfmt == takio::AudioFormat::Tak)
                ++n_out_tak;
            else if (dfmt == takio::AudioFormat::Takx)
                ++n_out_takx;
        }
        bool const is_decode_dir = n_out_flac + n_out_wav > 0u && n_out_flac + n_out_wav + n_copies == selected.size();
        bool const encode_to_tak = !is_decode_dir && n_out_tak > 0u && n_out_takx == 0u;

        if (opts.record) {
            // takc 2.14.0 and older did not record the names as they are spelled on the disk.
            std::unordered_map<std::string, std::string> source_names;
            std::unordered_map<std::string, std::string> copy_names;
            for (const auto &df : disk_files) source_names.emplace(df.rel_key, df.rel_name);
            scan_directory_tree(out_root, nullptr, scan_failures, [&](const std::filesystem::path &cur) {
                std::filesystem::path const rel = cur.lexically_relative(out_root);
                copy_names.emplace(normalize_collision_key(rel), recorded_name(rel));
            });
            for (auto &rec : selected) {
                if (!rec.st.src_hash.empty()) continue;
                auto const source = source_names.find(rec.st.src_rel_key);
                auto const copy = copy_names.find(rec.dst_key);
                if (source != source_names.end()) rec.src_rel = source->second;
                rec.st.src_name = rec.src_rel;
                rec.st.dst_name = copy != copy_names.end() ? copy->second : rec.dst_key;
            }
        }

        std::unordered_set<std::string> recorded_src_keys;
        recorded_src_keys.reserve(selected.size());
        for (const auto &rec : selected) recorded_src_keys.insert(rec.st.src_rel_key);

        if (bool header_written = true;
            opts.restore && !opts.dry_run && !append_to_folder_record(record_path, header_written, {})) {
            std::cerr << "Error: cannot write to '" << utf8_from_path(record_path) << "'; nothing was restored.\n";
            return 1;
        }

        InterruptGuard const sig_guard;

        if (moved_root_fallback) {
            std::cout << "Note: the record names another path for the source folder; checking the " << selected.size()
                      << " recorded source(s) found here.\n";
        }

        FolderProgressReporter progress("verify", selected.size(), !opts.quiet && is_stdout_tty());
        for (const auto &rec : selected) progress.change_work(0u, rec.st.src_size);

        size_t unchanged = 0u;
        size_t changed = 0u;
        size_t damaged = 0u;
        size_t moved = 0u;
        size_t gone = 0u;
        size_t new_files = 0u;
        size_t not_recorded = 0u;
        size_t newly_recorded = 0u; // these three with --record
        size_t differing = 0u;
        size_t lossy_copies = 0u;
        size_t not_compared = 0u;
        size_t restored = 0u; // with --restore
        size_t unopened = 0u;
        size_t processed = 0u;
        bool can_put_back = false; // without --restore
        bool interrupted = false;
        bool record_failed = false;
        bool any_copy_damaged = false;

        HashesAhead ahead(selected.size(), thread_count(opts.threads),
                          [&](size_t i, std::mutex &reading, const std::atomic<bool> &stop) {
                              HashesAhead::Original original;
                              const SourceState &st = selected[i].st;
                              if (st.src_hash.empty() || stop) return original;
                              std::filesystem::path const file = in_root / path_from_utf8(selected[i].src_rel);
                              std::string const name = utf8_from_path(file);
                              std::string const sig =
                                  compute_source_sidecar_sig(name, source_format(name), st.sidecar_sig == "0");
                              original.facts = source_facts(file, sig);
                              original.hash = whole_file_hash(
                                  file, sig.starts_with("1:") ? path_from_utf8(name + "c") : std::filesystem::path(),
                                  &reading, &stop);
                              return original;
                          });

        std::vector<size_t> missing_indices;
        for (size_t idx = 0u; idx < selected.size(); ++idx) {
            if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                interrupted = true;
                break;
            }
            ahead.go_on_from(idx);
            const RecordedSource &rec = selected[idx];
            const SourceState &st = rec.st;
            std::string const display_src = shown_name(rec.src_rel);
            progress.set_current(display_src);
            FileWork const work(progress, st.src_size);

            std::filesystem::path const src_fs = in_root / path_from_utf8(rec.src_rel);
            std::filesystem::path const dst_fs =
                out_root / path_from_utf8(st.dst_name.empty() ? rec.dst_key : st.dst_name);
            std::string const src_utf8 = utf8_from_path(src_fs);
            bool const missing = !disk_file_keys.contains(st.src_rel_key) && is_missing(src_fs);
            // What an ended restoration left: the damaged file under its other name, and nothing or the restored file
            // under its own.
            std::filesystem::path const kept = missing || (opts.restore && !has_recorded_facts(src_fs, st))
                                                   ? find_damaged_original(src_fs, &st)
                                                   : std::filesystem::path();
            std::filesystem::path const damaged_fs = missing && !kept.empty() ? kept : src_fs;
            takio::AudioFormat const src_fmt = source_format(src_utf8, utf8_from_path(damaged_fs));

            auto const write_line = [&](const SourceState &state) {
                bool header_written = true;
                return append_to_folder_record(record_path, header_written,
                                               state_content_line(state) + state_entry_line(rec.dst_key, state));
            };
            auto const record_restored = [&](const SourceState &state) {
                ++restored;
                progress.report_output((opts.dry_run ? "Would record: " : "Recorded: ") + display_src +
                                       " (restored by an earlier run)");
                if (!opts.dry_run && !write_line(state)) record_failed = true;
            };
            auto const report_damaged = [&](const std::string &why, const SourceState &state, bool as_recorded) {
                if (opts.restore) ahead.wait();
                CopyVerdict cv =
                    inspect_copy_for_damaged_source(out_root, rec.dst_key, state, src_fs, utf8_from_path(damaged_fs),
                                                    src_fmt, as_recorded, opts.restore, opts.threads);
                if (cv.interrupted || g_folder_interrupted.load(std::memory_order_relaxed)) {
                    interrupted = true;
                    return;
                }
                if (opts.restore && cv.can_restore) {
                    Restoration r;
                    r.note = "its date or size is not the recorded one";
                    if (as_recorded) {
                        r = restore_original(src_fs, damaged_fs, src_fmt, dst_fs, state, opts, progress);
                    }
                    if (r.result == Restoration::Result::Interrupted) {
                        interrupted = true;
                        return;
                    }
                    if (r.result == Restoration::Result::AlreadyRestored) { // by a second takc, a moment ago
                        record_restored(r.st);
                        return;
                    }
                    if (r.result == Restoration::Result::Restored) {
                        ++restored;
                        std::string line = opts.dry_run ? "Would restore: " : "Restored: ";
                        line += display_src;
                        line += " (";
                        line += why;
                        line += r.note;
                        line += ')';
                        progress.report_output(line);
                        if (!opts.dry_run) {
                            test_point("record");
                            if (!write_line(r.st)) record_failed = true;
                            test_point("recorded");
                        }
                        return;
                    }
                    cv.note += "; not restored: " + r.note;
                } else if (as_recorded && cv.can_restore) {
                    can_put_back = true;
                }
                if (cv.copy_damaged) any_copy_damaged = true;
                ++damaged;
                std::string line = "Damaged: ";
                line += display_src;
                line += " (";
                line += why;
                line += "; ";
                line += cv.note;
                line += ')';
                progress.report_output(line);
                if (!cv.restore_cmd.empty()) {
                    progress.report_output("  Restore: " + cv.restore_cmd);
                }
            };

            if (!missing && (opts.record || !st.src_hash.empty()) &&
                (!can_open(src_fs) ||
                 (st.sidecar_sig.starts_with("1:") && !is_missing(path_from_utf8(src_utf8 + "c")) &&
                  !can_open(path_from_utf8(src_utf8 + "c"))))) {
                ++unopened;
                progress.report_output("Not checked: " + display_src +
                                       " (cannot be opened; it may be in use, or you may not have permission)");
                ++processed;
                progress.advance(processed, damaged);
                continue;
            }
            if (missing && !kept.empty()) {
                report_damaged("only '" + utf8_from_path(kept.filename()) +
                                   "' is there; its restoration was interrupted",
                               st, true);
                if (interrupted || record_failed) break;
                ++processed;
                progress.advance(processed, damaged);
                continue;
            }
            if (!missing && !kept.empty()) {
                ahead.wait();
                Restoration const r = restore_original(src_fs, kept, src_fmt, dst_fs, st, opts, progress);
                if (r.result == Restoration::Result::Interrupted) {
                    interrupted = true;
                    break;
                }
                if (r.result == Restoration::Result::AlreadyRestored) {
                    record_restored(r.st);
                    if (record_failed) break;
                    ++processed;
                    progress.advance(processed, damaged);
                    continue;
                }
            }

            if (st.src_hash.empty()) {
                if (missing) {
                    ++gone;
                    progress.report_output("Gone: " + display_src);
                } else if (!opts.record) {
                    ++not_recorded;
                } else {
                    test_point("compare");
                    Comparison const c = compare_with_copy(src_fs, dst_fs, st, opts.threads);
                    if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                        interrupted = true;
                        break;
                    }
                    switch (c.result) {
                    case Comparison::Result::Same:
                        test_point("record");
                        if (!write_line(c.st)) {
                            record_failed = true;
                            break;
                        }
                        test_point("recorded");
                        ++newly_recorded;
                        ++unchanged;
                        break;
                    case Comparison::Result::Differs:
                        ++differing;
                        ++not_recorded;
                        progress.report_output("Differs: " + display_src + " (differs from its copy: " + c.why + ")");
                        break;
                    case Comparison::Result::Damaged:
                        report_damaged(c.why, c.st, true);
                        break;
                    case Comparison::Result::BothDamaged:
                        ++damaged;
                        any_copy_damaged = true;
                        progress.report_output("Damaged: " + display_src + " (" + c.why + ")");
                        break;
                    case Comparison::Result::LossyCopy:
                        ++lossy_copies;
                        ++not_recorded;
                        break;
                    case Comparison::Result::NotCompared:
                        ++not_compared;
                        ++not_recorded;
                        progress.report_output("Not recorded: " + display_src + " (" + c.why + ")");
                        break;
                    }
                    if (interrupted || record_failed) break;
                }
                ++processed;
                progress.advance(processed, damaged);
                continue;
            }

            if (missing) {
                missing_indices.push_back(idx);
                ++processed;
                progress.advance(processed, damaged);
                continue;
            }

            test_point("verify_source");
            if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                interrupted = true;
                break;
            }

            bool const no_corr = (st.sidecar_sig == "0");
            std::string const cur_sidecar_sig = compute_source_sidecar_sig(src_utf8, src_fmt, no_corr);
            std::filesystem::path const corr_fs =
                cur_sidecar_sig.starts_with("1:") ? path_from_utf8(src_utf8 + "c") : std::filesystem::path();

            std::string cur_hash = ahead.take(idx, source_facts(src_fs, cur_sidecar_sig));
            // Read once more when it seems to be damaged: another takc may have put it back meanwhile.
            if (cur_hash.empty() || (cur_hash != st.src_hash && source_is_as_recorded(src_fs, src_fmt, st))) {
                cur_hash = whole_file_hash(src_fs, corr_fs);
            }
            if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                interrupted = true;
                break;
            }

            bool const as_recorded = source_is_as_recorded(src_fs, src_fmt, st);

            if (cur_hash.empty()) {
                report_damaged("cannot be read", st, as_recorded);
                if (interrupted || record_failed) break;
                ++processed;
                progress.advance(processed, damaged);
                continue;
            }

            if (cur_hash == st.src_hash) {
                ++unchanged;
                ++processed;
                progress.advance(processed, damaged);
                continue;
            }

            // MD5 differs from the record.
            bool const has_own_checks = (src_fmt == takio::AudioFormat::Flac || src_fmt == takio::AudioFormat::Tak ||
                                         src_fmt == takio::AudioFormat::Takx);
            if (has_own_checks) {
                std::string check_err;
                bool const intact = verify_source_own_checks(src_utf8, src_fmt, st, opts.threads, check_err);
                if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                    interrupted = true;
                    break;
                }
                if (intact) {
                    ++changed;
                    progress.report_output("Changed: " + display_src + " (changed, its audio is intact)");
                } else {
                    report_damaged(check_err.empty() ? "format check failed" : check_err, st, as_recorded);
                    if (interrupted || record_failed) break;
                }
            } else {
                if (as_recorded) {
                    report_damaged("content changed without a new date or size", st, as_recorded);
                    if (interrupted || record_failed) break;
                } else {
                    AudioChange change;
                    if (!is_copy(st)) {
                        change = compare_changed_audio(src_fs, src_fmt, dst_fs, st, opts.threads,
                                                       opts.ignore_header_size, std::nullopt);
                    } else if (is_lossy_music(src_fmt)) {
                        std::string const spot = damaged_spot(src_fs, dst_fs, st);
                        if (!spot.empty()) {
                            change = {AudioChange::Kind::OneSpot, "only " + spot + " differ from its copy"};
                        }
                    }
                    if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                        interrupted = true;
                        break;
                    }
                    if (change.kind == AudioChange::Kind::OneSpot) {
                        report_damaged("it has a new date, and " + change.text + ": damaged, or edited in one spot", st,
                                       false);
                        if (interrupted || record_failed) break;
                    } else {
                        ++changed;
                        std::string line = "Changed: " + display_src + " (changed since the conversion";
                        if (change.kind == AudioChange::Kind::SameAudio) line += ", but not its audio";
                        if (change.kind == AudioChange::Kind::Edited) line += ": " + change.text;
                        progress.report_output(line + (is_copy(st) ? "; copy it again)" : "; convert it again)"));
                    }
                }
            }

            ++processed;
            progress.advance(processed, damaged);
        }

        if (record_failed) {
            progress.finish(processed, damaged);
            std::cerr << "Error: cannot write to '" << utf8_from_path(record_path) << "'.\n";
            return 1;
        }

        // Match missing recorded sources against unrecorded audio files by size and MD5.
        if (!interrupted) {
            std::unordered_multimap<uint64_t, size_t> missing_by_size;
            for (size_t const midx : missing_indices) {
                missing_by_size.emplace(selected[midx].st.src_size, midx);
            }
            std::unordered_set<size_t> matched_missing;
            std::vector<std::pair<std::string, std::string>> moved_pairs;

            for (const auto &df : disk_files) {
                if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                    interrupted = true;
                    break;
                }
                if (recorded_src_keys.contains(df.rel_key)) continue;
                if (in_place && record.outputs.contains(df.rel_key)) continue;

                bool const supported_src =
                    is_decode_dir
                        ? (df.fmt == takio::AudioFormat::Tak || df.fmt == takio::AudioFormat::Takx)
                        : (df.fmt != takio::AudioFormat::Unknown && df.fmt != takio::AudioFormat::Raw &&
                           !(encode_to_tak ? df.fmt == takio::AudioFormat::Tak : df.fmt == takio::AudioFormat::Takx));
                if (!supported_src && !belongs_to_music(df.path) && !is_lossy_music(df.fmt)) continue;

                auto const [first, last] = missing_by_size.equal_range(df.size);
                if (first == last) {
                    new_files += supported_src ? 1u : 0u;
                    continue;
                }

                std::string const df_ext = lower_extension(df.path);
                std::string const df_sidecar = compute_source_sidecar_sig(df.utf8, df.fmt, /*no_correction=*/false);
                bool const df_has_corr = df_sidecar.starts_with("1:");
                std::string hash_plain;
                std::string hash_with_corr;
                bool computed_plain = false;
                bool computed_corr = false;

                std::vector<size_t> candidates;
                for (auto it = first; it != last; ++it) {
                    size_t const midx = it->second;
                    const RecordedSource &mrec = selected[midx];
                    if (lower_extension(path_from_utf8(mrec.src_rel)) != df_ext) continue;
                    bool const want_corr = mrec.st.sidecar_sig.starts_with("1:");
                    if (want_corr && !df_has_corr) continue;
                    std::string const &h = [&]() -> const std::string & {
                        if (want_corr) {
                            if (!computed_corr) {
                                hash_with_corr = whole_file_hash(df.path, path_from_utf8(df.utf8 + "c"));
                                computed_corr = true;
                            }
                            return hash_with_corr;
                        }
                        if (!computed_plain) {
                            hash_plain = whole_file_hash(df.path);
                            computed_plain = true;
                        }
                        return hash_plain;
                    }();
                    if (g_folder_interrupted.load(std::memory_order_relaxed)) {
                        interrupted = true;
                        break;
                    }
                    if (!h.empty() && h == mrec.st.src_hash) candidates.push_back(midx);
                }
                if (interrupted) break;

                if (candidates.empty()) {
                    new_files += supported_src ? 1u : 0u;
                    continue;
                }
                std::sort(candidates.begin(), candidates.end());
                size_t const chosen = candidates.front();
                for (auto it = first; it != last; ++it) {
                    if (it->second == chosen) {
                        missing_by_size.erase(it);
                        break;
                    }
                }
                matched_missing.insert(chosen);
                moved_pairs.emplace_back(shown_name(selected[chosen].src_rel), shown_name(df.rel_name));
            }

            if (!interrupted) {
                std::sort(moved_pairs.begin(), moved_pairs.end());
                for (const auto &[old_s, new_s] : moved_pairs) {
                    ++moved;
                    std::string line = "Moved: ";
                    line += old_s;
                    line += " -> ";
                    line += new_s;
                    progress.report_output(line);
                }
                for (size_t const midx : missing_indices) {
                    if (matched_missing.contains(midx)) continue;
                    ++gone;
                    progress.report_output("Gone: " + shown_name(selected[midx].src_rel));
                }
            }
        }

        progress.finish(processed, damaged);

        if (interrupted) {
            std::cerr << "Interrupted: stopped before completing remaining files.\n";
        }

        size_t const checked_recorded = unchanged + restored + changed + damaged + moved + gone + unopened;
        std::cout << "Sources: " << checked_recorded << " recorded (" << unchanged << " unchanged, ";
        if (opts.restore) std::cout << restored << (opts.dry_run ? " to restore, " : " restored, ");
        std::cout << changed << " changed, " << damaged << " damaged, " << moved << " moved, " << gone << " gone";
        if (unopened > 0u) std::cout << ", " << unopened << " that cannot be opened";
        std::cout << "), " << new_files << " new, " << not_recorded << " not recorded\n";
        if (can_put_back) {
            std::cout << "Note: to put damaged originals back from their copies, run:\n"
                      << "  takc --verify --source " << quote_shell_path(in_root) << " --restore "
                      << quote_shell_path(out_root) << "\n";
        }
        if (opts.dry_run) std::cout << "Dry run: nothing was written.\n";
        if (opts.record) {
            std::cout << "Compared with their copies: " << newly_recorded << " the same and now recorded, " << differing
                      << " different, " << lossy_copies << " with a lossy copy, " << not_compared << " not compared\n";
        } else if (not_recorded > 0u) {
            std::cout
                << "Note: " << not_recorded
                << " file(s) have no source MD5 in the record. To compare them with their copies and record them, "
                   "run:\n"
                << "  takc --verify --source " << quote_shell_path(in_root) << " --record "
                << quote_shell_path(out_root) << "\n";
        }

        return (damaged == 0u && differing == 0u && unopened == 0u && !any_copy_damaged && scan_failures.empty() &&
                !interrupted)
                   ? 0
                   : 1;
    }

} // namespace takc_cli
