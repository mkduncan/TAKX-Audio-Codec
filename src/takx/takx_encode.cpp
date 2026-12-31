// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/det_math.hpp"
#include "takx/md5.hpp"
#include "takx/psycho.hpp"
#include "takx/worker_pool.hpp"
#include "takx_codec_internal.hpp"

#include "takx/rx.hpp"
#include "lean_c.hpp"
#include "vtable.hpp"
#if defined(__GNUC__) && !defined(__clang__) && defined(__x86_64__)
#define RX_AVX2_PATH 1
#include "lean.hpp"
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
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
#include <vector>

namespace takx {

    using namespace codec_detail;

    namespace codec_detail {
        int compute_base_frame_samples(int preset, bool max_compression, uint32_t sample_rate,
                                       SampleFormat fmt) noexcept {
            int const p = std::clamp(preset, 0, 4);
            if (RX(FRAME, 0) > 0) return RX(FRAME, 0);
            int base = (p == 0) ? 8192 : ((p == 1) ? 12288 : ((p == 2) ? 16384 : (max_compression ? 49152 : 32768)));
            if (sample_rate > 96000u)
                base = (p >= 3) ? 24576 : std::min(65536, (base * 3) / 2);
            else if (sample_rate > 48000u)
                base = std::min(49152, (base * 5) / 4);
            else if (p >= 3 && sample_rate <= 16000u)
                base = 8192;
            if (p >= 3 && (fmt == SampleFormat::Float32 || fmt == SampleFormat::Float64))
                base = std::min(base, (p >= 4) ? 8192 : 24576);
            return base;
        }
    } // namespace codec_detail

    TakxEncodeResult TakxCodec::encode_file(const std::string &wav_path, const std::string &takx_path,
                                            const TakxConfig &cfg) {
        std::vector<char> in_io_buf(size_t{512} * 1024u);
        std::ifstream ifs;
        ifs.rdbuf()->pubsetbuf(in_io_buf.data(), static_cast<std::streamsize>(in_io_buf.size()));
        ifs.open(wav_path, std::ios::binary);
        if (!ifs) throw std::runtime_error("TAK-X: cannot open input WAV file: " + wav_path);
        ifs.seekg(0, std::ios::end);
        uint64_t const fsize = static_cast<uint64_t>(ifs.tellg());
        ifs.seekg(0, std::ios::beg);

        std::string corr_path;
        bool const want_corr = (cfg.lossy_quality >= 0 && cfg.write_correction);
        if (want_corr) {
            corr_path = cfg.correction_file.empty() ? (takx_path + "c") : cfg.correction_file;
            if (corr_path == takx_path) {
                throw std::runtime_error("TAK-X: hybrid correction path cannot equal main .takx output path");
            }
        }

        static std::atomic<uint64_t> tmp_seq{0};
        std::string const suffix =
            ".takx_tmp_" + std::to_string(++tmp_seq) + "_" +
            std::to_string(static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::string const tmp_takx_path = takx_path + suffix;
        std::string const tmp_corr_path = want_corr ? (corr_path + suffix) : std::string{};

        struct FileCleanupGuard {
            // Made here: while an exception is thrown, there may be no memory for them.
            std::filesystem::path p1;
            std::filesystem::path p2;
            bool committed = false;
            ~FileCleanupGuard() noexcept {
                if (!committed) {
                    std::error_code ec;
                    if (!p1.empty()) std::filesystem::remove(p1, ec);
                    if (!p2.empty()) std::filesystem::remove(p2, ec);
                }
            }
        };

        TakxEncodeResult enc_res;
        FileCleanupGuard guard{tmp_takx_path, tmp_corr_path, false};
        {
            std::vector<char> out_io_buf(size_t{512} * 1024u);
            std::ofstream ofs;
            ofs.rdbuf()->pubsetbuf(out_io_buf.data(), static_cast<std::streamsize>(out_io_buf.size()));
            ofs.open(tmp_takx_path, std::ios::binary | std::ios::trunc);
            if (!ofs) throw std::runtime_error("TAK-X: cannot create output TAK-X file: " + takx_path);

            std::ofstream corr_ofs;
            std::ostream *corr_ptr = nullptr;
            if (want_corr) {
                corr_ofs.open(tmp_corr_path, std::ios::binary | std::ios::trunc);
                if (!corr_ofs) throw std::runtime_error("TAK-X: cannot create .takxc correction file: " + corr_path);
                corr_ptr = &corr_ofs;
            }

            enc_res = encode_stream(ifs, ofs, cfg, fsize, corr_ptr);
            ofs.flush();
            if (!ofs) throw std::runtime_error("TAK-X: failed writing output TAK-X file: " + takx_path);
            if (corr_ptr != nullptr) {
                corr_ofs.flush();
                if (!corr_ofs) throw std::runtime_error("TAK-X: failed writing .takxc correction file: " + corr_path);
            }
        }

        auto atomic_rename = [](const std::string &src, const std::string &dst) {
            std::error_code ec;
            std::filesystem::rename(src, dst, ec);
            if (ec) {
                throw std::runtime_error("TAK-X: failed to finalize output file '" + dst + "': " + ec.message());
            }
        };
        atomic_rename(tmp_takx_path, takx_path);
        guard.p1.clear();
        if (want_corr) {
            atomic_rename(tmp_corr_path, corr_path);
            guard.p2.clear();
        }
        guard.committed = true;
        return enc_res;
    }

    static constexpr const char *kNotExactFile =
        "TAK-X: --strict-archival failed: exact whole-file WAV/RF64 roundtrip requires lossless (or -lossy -c hybrid) "
        "encoding from a seekable input with preserved metadata <= 256 MiB (-wm1)";

    void TakxCodec::check_wav_input(std::istream &wav_in, uint64_t input_file_size, const TakxConfig &cfg) {
        ExtendedWavInfo const wav = parse_extended_wav(wav_in, cfg.ignore_header_size, input_file_size);
        if (!wav.unknown_length && wav.head.size() + wav.data_bytes > input_file_size) {
            throw std::runtime_error("TAK-X: truncated WAV PCM data (fewer samples than header declared)");
        }
        if (cfg.require_exact_file &&
            (wav.unknown_length || cfg.wave_metadata_mode == 0 || (cfg.lossy_quality >= 0 && !cfg.write_correction) ||
             input_file_size - wav.data_bytes > kMaxMetaChunkBytes - 16ULL)) {
            throw std::runtime_error(kNotExactFile);
        }
    }

    TakxEncodeResult TakxCodec::encode_stream(std::istream &wav_in, std::ostream &takx_out, const TakxConfig &cfg,
                                              uint64_t input_file_size, std::ostream *corr_out) {
        bool const is_stdin = (&wav_in == &std::cin);
        bool const is_stdout = (&takx_out == &std::cout);
        bool const is_lossy = (cfg.lossy_quality >= 0);
        bool const write_corr = (is_lossy && cfg.write_correction && corr_out != nullptr);

        // Validate tags upfront before emitting any bytes.
        std::vector<uint8_t> tags_payload;
        if (!cfg.tags.empty()) {
            tags_payload = serialize_tags_payload(cfg.tags);
        }

        ExtendedWavInfo wav = parse_extended_wav(wav_in, cfg.ignore_header_size, input_file_size);

        bool const can_seek_in = (!is_stdin && !wav.unknown_length && input_file_size > 0);
        bool tail_captured = false;
        if (can_seek_in && cfg.wave_metadata_mode != 0) {
            uint64_t const tail_start = static_cast<uint64_t>(wav.head.size()) + wav.data_bytes;
            if (tail_start >= input_file_size) {
                tail_captured = true;
            } else {
                uint64_t const tail_len = input_file_size - tail_start;
                if (static_cast<uint64_t>(wav.head.size()) <= kMaxMetaChunkBytes - 16ULL &&
                    tail_len <= kMaxMetaChunkBytes - 16ULL - static_cast<uint64_t>(wav.head.size())) {
                    auto const saved = wav_in.tellg();
                    wav_in.seekg(static_cast<std::streamoff>(tail_start), std::ios::beg);
                    wav.tail.resize(static_cast<size_t>(tail_len));
                    if (read_exact(wav_in, wav.tail.data(), static_cast<size_t>(tail_len))) {
                        tail_captured = true;
                    } else {
                        wav.tail.clear();
                    }
                    wav_in.clear();
                    wav_in.seekg(saved, std::ios::beg);
                }
            }
        }

        bool const wave_meta_fits = (cfg.wave_metadata_mode != 0) &&
                                    (static_cast<uint64_t>(wav.head.size()) <= kMaxMetaChunkBytes - 16ULL) &&
                                    (static_cast<uint64_t>(wav.tail.size()) <=
                                     kMaxMetaChunkBytes - 16ULL - static_cast<uint64_t>(wav.head.size()));
        bool const write_wave_meta = wave_meta_fits;
        bool const exact_file = (write_wave_meta && can_seek_in && tail_captured && (!is_lossy || write_corr));
        if (cfg.require_exact_file && !exact_file) {
            throw std::runtime_error(kNotExactFile);
        }

        TakxStreamInfo hdr_info;
        hdr_info.version = 2u;
        hdr_info.format = wav.format;
        hdr_info.bits_per_sample = wav.bits_per_sample;
        hdr_info.sample_rate = wav.sample_rate;
        hdr_info.channels = wav.channels;
        hdr_info.channel_mask = wav.channel_mask;
        hdr_info.total_samples = wav.total_samples;
        hdr_info.flags = 0u;
        if (write_wave_meta) hdr_info.flags |= kFlagHasWaveMeta;
        if (cfg.write_seek_table) hdr_info.flags |= kFlagHasSeekTable;
        if (cfg.write_md5) hdr_info.flags |= kFlagHasMd5;
        if (!is_lossy && exact_file) hdr_info.flags |= kFlagExactFile;
        if (!cfg.tags.empty()) hdr_info.flags |= kFlagHasTags;
        if (is_lossy) {
            hdr_info.flags |= kFlagLossy;
            hdr_info.lossy_quality = static_cast<uint8_t>(std::clamp(cfg.lossy_quality, 0, 5));
        }

        std::shared_ptr<const detail::ValueTable> vtab;
        std::vector<uint8_t> vtab_payload;
        if (RX(VTAB, 0) != 0 && can_seek_in && !is_lossy && (wav.format == SampleFormat::Int16 || wav.format == SampleFormat::Int24)) {
            auto const saved = wav_in.tellg();
            vtab = detail::ValueTable::find(wav_in, wav.data_bytes, wav.format == SampleFormat::Int16 ? 2 : 3, vtab_payload);
            if (vtab != nullptr && wav.channels == 2 && RX(VTABT, 1) != 0 && !vtab->pays(wav_in, static_cast<std::streamoff>(saved), wav.data_bytes, vtab_payload.size())) vtab = nullptr;
            wav_in.clear();
            wav_in.seekg(saved, std::ios::beg);
            if (vtab != nullptr) hdr_info.flags |= detail::kFlagHasValueTable;
        }

        uint64_t bytes_written = 0;
        auto hdr_bytes = serialize_header(hdr_info);
        takx_out.write(reinterpret_cast<const char *>(hdr_bytes.data()),
                       static_cast<std::streamsize>(hdr_bytes.size()));
        if (!takx_out) throw std::runtime_error("TAK-X: failed to write header");
        bytes_written += hdr_bytes.size();

        std::vector<uint8_t> meta_payload;
        if (write_wave_meta) {
            meta_payload.reserve(16u + wav.head.size() + wav.tail.size());
            rans::push_u64_le(meta_payload, static_cast<uint64_t>(wav.head.size()));
            rans::push_u64_le(meta_payload, static_cast<uint64_t>(wav.tail.size()));
            meta_payload.insert(meta_payload.end(), wav.head.begin(), wav.head.end());
            meta_payload.insert(meta_payload.end(), wav.tail.begin(), wav.tail.end());
            write_chunk(takx_out, kChunkWaveMeta, meta_payload, bytes_written);
        }

        if (!tags_payload.empty()) {
            write_chunk(takx_out, kChunkTags, tags_payload, bytes_written);
        }
        if (vtab != nullptr) write_chunk(takx_out, detail::kChunkValueTable, vtab_payload, bytes_written);

        // Initialize .takxc correction sidecar if requested.
        uint64_t corr_bytes_written = 0;
        CorrHeaderInfo corr_hdr;
        std::vector<SeekEntry> corr_seek_entries;
        if (write_corr) {
            corr_hdr.orig_format = wav.format;
            corr_hdr.orig_bps = wav.bits_per_sample;
            corr_hdr.flags = 0u;
            if (write_wave_meta) corr_hdr.flags |= kFlagHasWaveMeta;
            if (cfg.write_seek_table) corr_hdr.flags |= kFlagHasSeekTable;
            if (exact_file) corr_hdr.flags |= kFlagExactFile;
            corr_hdr.sample_rate = wav.sample_rate;
            corr_hdr.channels = wav.channels;
            corr_hdr.total_samples = wav.total_samples;
            auto ch_bytes = serialize_corr_header(corr_hdr);
            corr_out->write(reinterpret_cast<const char *>(ch_bytes.data()),
                            static_cast<std::streamsize>(ch_bytes.size()));
            if (!(*corr_out)) throw std::runtime_error("TAK-X: failed to write correction header");
            corr_bytes_written += ch_bytes.size();
            if (write_wave_meta) {
                write_chunk(*corr_out, kChunkWaveMeta, meta_payload, corr_bytes_written);
            }
        }

        int const preset = std::clamp(cfg.preset, 0, 4);
        int const base_frame_samples =
            compute_base_frame_samples(preset, cfg.max_compression, wav.sample_rate, wav.format);

        int num_threads = cfg.threads;
        if (num_threads <= 0) {
            unsigned int const hc = std::thread::hardware_concurrency();
            num_threads = static_cast<int>(std::clamp(hc == 0u ? 1u : hc, 1u, 16u));
        } else {
            num_threads = std::min(num_threads, 64);
        }

        std::unique_ptr<takx::WorkerPool> pool;
        if (num_threads > 1) {
            pool = std::make_unique<takx::WorkerPool>(static_cast<size_t>(num_threads));
        }

        std::unique_ptr<takx::PsychoacousticProcessor> psycho;
        if (is_lossy) {
            int const eff_psy_bps =
                (wav.bits_per_sample == 8u || wav.bits_per_sample == 16u) ? static_cast<int>(wav.bits_per_sample) : 24;
            psycho = std::make_unique<takx::PsychoacousticProcessor>(static_cast<int>(wav.sample_rate),
                                                                     static_cast<int>(wav.channels), eff_psy_bps,
                                                                     std::clamp(cfg.lossy_quality, 0, 5));
        }

        takx::Md5 main_md5_ctx;
        takx::Md5 orig_md5_ctx;
        std::vector<SeekEntry> seek_entries;
        std::deque<std::future<EncodedFrameJobResult>> in_flight;
        size_t const max_in_flight = (pool != nullptr) ? static_cast<size_t>(num_threads * 2) : 1u;

        uint64_t total_frames = 0;
        double sum_macs = 0.0;
        uint64_t pitch_sf_total = 0;
        uint64_t sparse_sf_total = 0;
        uint64_t nlms_ch_total = 0;
        uint64_t delay_fir_total = 0;
        EncoderWorkCounter enc_work_total{};

        uint64_t samples_written = 0;
        auto drain_one = [&]() {
            EncodedFrameJobResult res = in_flight.front().get();
            in_flight.pop_front();
            SeekEntry se;
            se.start_sample = res.start_sample;
            se.file_offset = bytes_written;
            se.n_samples = res.n_samples;
            seek_entries.push_back(se);
            write_chunk(takx_out, kChunkAudioFrame, res.chunk_payload, bytes_written);
            if (write_corr) {
                SeekEntry cse;
                cse.start_sample = res.start_sample;
                cse.file_offset = corr_bytes_written;
                cse.n_samples = res.n_samples;
                corr_seek_entries.push_back(cse);
                write_chunk(*corr_out, kChunkCorrFrame, res.corr_chunk_payload, corr_bytes_written);
            }
            total_frames++;
            sum_macs += res.stats.decode_macs;
            pitch_sf_total += res.stats.pitch_subframes;
            sparse_sf_total += res.stats.sparse_subframes;
            nlms_ch_total += res.stats.nlms_channels;
            if (res.stats.used_delay_fir) delay_fir_total++;
            enc_work_total += res.stats.enc_work;
            samples_written += res.n_samples;
            if (cfg.progress) cfg.progress(samples_written, wav.unknown_length ? 0u : wav.total_samples);
        };

        std::vector<uint8_t> pending_pcm;
        size_t const max_buf_bytes = static_cast<size_t>(base_frame_samples) * wav.block_align;
        pending_pcm.reserve(max_buf_bytes * 2u);

        uint64_t bytes_remaining = wav.unknown_length ? std::numeric_limits<uint64_t>::max() : wav.data_bytes;
        uint64_t samples_dispatched = 0;
        uint64_t total_pcm_bytes = 0;
        bool eof_reached = false;

        auto refill_pcm = [&]() {
            if (eof_reached) return;
            while (pending_pcm.size() < max_buf_bytes && bytes_remaining > 0) {
                size_t const want =
                    static_cast<size_t>(std::min<uint64_t>(max_buf_bytes - pending_pcm.size(), bytes_remaining));
                size_t const old_sz = pending_pcm.size();
                pending_pcm.resize(old_sz + want);
                wav_in.read(reinterpret_cast<char *>(pending_pcm.data() + old_sz), static_cast<std::streamsize>(want));
                size_t const got = static_cast<size_t>(wav_in.gcount());
                pending_pcm.resize(old_sz + got);
                if (!wav.unknown_length) bytes_remaining -= got;
                if (got == 0) {
                    eof_reached = true;
                    break;
                }
            }
            if (!wav.unknown_length && bytes_remaining == 0) eof_reached = true;
        };

        while (true) {
            refill_pcm();
            int const avail_samples = static_cast<int>(pending_pcm.size() / wav.block_align);
            if (avail_samples == 0) {
                if (!pending_pcm.empty()) {
                    throw std::runtime_error("TAK-X: input PCM stream ends with incomplete sample frame");
                }
                break;
            }

            int frame_n = std::min(avail_samples, base_frame_samples);
            if (cfg.enable_adaptive_frames && preset >= 1 && avail_samples >= 2048) {
                bool const split_long_nonstationary =
                    (preset >= 4 && cfg.max_compression && base_frame_samples > 32768);
                frame_n =
                    choose_adaptive_frame_len(pending_pcm.data(), avail_samples, base_frame_samples, wav.format,
                                              wav.channels, wav.block_align, split_long_nonstationary, &enc_work_total);
            }

            size_t const frame_bytes = static_cast<size_t>(frame_n) * wav.block_align;
            std::vector<uint8_t> orig_chunk(pending_pcm.begin(),
                                            pending_pcm.begin() + static_cast<std::ptrdiff_t>(frame_bytes));
            pending_pcm.erase(pending_pcm.begin(), pending_pcm.begin() + static_cast<std::ptrdiff_t>(frame_bytes));
            total_pcm_bytes += orig_chunk.size();

            std::vector<uint8_t> main_chunk;
            std::vector<uint8_t> corr_orig_chunk;
            if (is_lossy) {
                if (write_corr) {
                    orig_md5_ctx.update(orig_chunk.data(), orig_chunk.size());
                }
                apply_psycho_to_raw_chunk(*psycho, orig_chunk, wav.format, wav.channels, frame_n, main_chunk);
                if (cfg.write_md5 || write_corr) {
                    main_md5_ctx.update(main_chunk.data(), main_chunk.size());
                }
                if (write_corr) {
                    corr_orig_chunk = std::move(orig_chunk);
                }
            } else {
                if (cfg.write_md5) {
                    main_md5_ctx.update(orig_chunk.data(), orig_chunk.size());
                }
                main_chunk = std::move(orig_chunk);
            }

            uint64_t const start_s = samples_dispatched;
            samples_dispatched += static_cast<uint64_t>(frame_n);

            // `cfg` is not copied: MSVC ends the program when a capture that follows a moved vector throws.
            if (vtab != nullptr) main_chunk = vtab->number(main_chunk);
            auto encode_job = [raw = std::move(main_chunk), orig = std::move(corr_orig_chunk), write_corr,
                               fmt = wav.format, ch = wav.channels, n = frame_n, start_s,
                               &cfg]() -> EncodedFrameJobResult {
                EncodedFrameJobResult job;
                job.start_sample = start_s;
                job.n_samples = static_cast<uint32_t>(n);

                std::vector<uint8_t> encoded;
                if (fmt == SampleFormat::Float32) {
                    std::vector<std::vector<uint32_t>> bits;
                    unpack_pcm_float32(raw.data(), ch, n, bits);
                    encoded = detail::encode_float32_frame(bits, n, cfg, &job.stats);
                } else if (fmt == SampleFormat::Float64) {
                    std::vector<std::vector<uint64_t>> bits;
                    unpack_pcm_float64(raw.data(), ch, n, bits);
                    encoded = detail::encode_float64_frame(bits, n, cfg, &job.stats);
                } else {
                    if (RX(LEAN, 0) != 0 && cfg.preset == 0 && (fmt == SampleFormat::Int16 || fmt == SampleFormat::Int24) && ch == 2)
                    {
#ifdef RX_AVX2_PATH
                        if (takx::simd::cpu_supports_avx2()) encoded = detail::lean::encode_stereo(raw.data(), n, fmt == SampleFormat::Int24);
                        else
#endif
                            encoded = detail::lean_c::encode_stereo(raw.data(), n, fmt == SampleFormat::Int24);
                    }
                    std::vector<std::vector<int64_t>> planar;
                    if (encoded.empty()) unpack_pcm_int(raw.data(), fmt, ch, n, planar);
                    static int const probe = RX(PROBE, 0), probe_t = RX(PROBET, 3);
                    if (encoded.empty() && probe > 0) {
                        static int idx = 0;
                        static bool use_full = false;
                        if (idx++ % probe == 0) {
                            auto copy = planar;
                            encoded = detail::encode_int_frame(copy, n, cfg, &job.stats);
                            rx_full = true;
                            auto full = detail::encode_int_frame(planar, n, cfg, &job.stats);
                            rx_full = false;
                            use_full = full.size() * 1000u < encoded.size() * static_cast<size_t>(1000 - probe_t);
                            if (full.size() < encoded.size()) encoded = std::move(full);
                        } else {
                            rx_full = use_full;
                            encoded = detail::encode_int_frame(planar, n, cfg, &job.stats);
                            rx_full = false;
                        }
                    }
                    if (encoded.empty())
                    encoded = detail::encode_int_frame(planar, n, cfg, &job.stats);
                }

                job.chunk_payload.reserve(12u + encoded.size());
                rans::push_u64_le(job.chunk_payload, start_s);
                rans::push_u32_le(job.chunk_payload, static_cast<uint32_t>(n));
                job.chunk_payload.insert(job.chunk_payload.end(), encoded.begin(), encoded.end());

                if (write_corr) {
                    auto cbytes = encode_correction_payload(orig.data(), raw.data(), fmt, ch, n, cfg.preset);
                    job.corr_chunk_payload.reserve(12u + cbytes.size());
                    rans::push_u64_le(job.corr_chunk_payload, start_s);
                    rans::push_u32_le(job.corr_chunk_payload, static_cast<uint32_t>(n));
                    job.corr_chunk_payload.insert(job.corr_chunk_payload.end(), cbytes.begin(), cbytes.end());
                }
                return job;
            };

            if (pool != nullptr) {
                in_flight.push_back(pool->submit(std::move(encode_job)));
                while (in_flight.size() >= max_in_flight) drain_one();
            } else {
                std::promise<EncodedFrameJobResult> prom;
                prom.set_value(encode_job());
                in_flight.push_back(prom.get_future());
                drain_one();
            }
        }

        while (!in_flight.empty()) drain_one();

        if (!wav.unknown_length && samples_dispatched != wav.total_samples) {
            throw std::runtime_error("TAK-X: truncated WAV PCM data (fewer samples than header declared)");
        }

        uint64_t seek_table_offset = 0;
        bool seek_table_omitted = false;
        if (cfg.write_seek_table) {
            if (seek_entries.size() <= static_cast<size_t>(kMaxSeekTableEntries)) {
                seek_table_offset = bytes_written;
                auto st_payload = serialize_seek_table_payload(seek_entries);
                write_chunk(takx_out, kChunkSeekTable, st_payload, bytes_written);
            } else {
                hdr_info.flags &= static_cast<uint8_t>(~kFlagHasSeekTable);
                seek_table_omitted = true;
            }
        }

        std::array<uint8_t, 16> md5_digest{};
        if (cfg.write_md5 || write_corr) {
            main_md5_ctx.finalize();
            md5_digest = main_md5_ctx.digest();
        }
        std::array<uint8_t, 16> orig_md5_digest = md5_digest;
        if (write_corr) {
            orig_md5_ctx.finalize();
            orig_md5_digest = orig_md5_ctx.digest();
        }

        std::array<uint8_t, kFooterSize> footer{};
        footer[0] = kChunkFooter;
        write_u64(footer.data() + 1u, samples_dispatched);
        write_u64(footer.data() + 9u, total_frames);
        write_u64(footer.data() + 17u, seek_table_offset);
        if (cfg.write_md5) {
            std::memcpy(footer.data() + 25u, md5_digest.data(), 16u);
        }
        uint32_t const fcrc = detail::crc32_ieee(footer.data(), 41u);
        write_u32(footer.data() + 41u, fcrc);
        footer[45] = '2';
        footer[46] = 'X';
        footer[47] = 'K';
        footer[48] = 'T';

        takx_out.write(reinterpret_cast<const char *>(footer.data()), static_cast<std::streamsize>(footer.size()));
        if (!takx_out) throw std::runtime_error("TAK-X: failed to write stream footer");
        bytes_written += footer.size();

        if (!is_stdout && (hdr_info.total_samples != samples_dispatched || seek_table_omitted)) {
            takx_out.seekp(0, std::ios::beg);
            if (takx_out) {
                hdr_info.total_samples = samples_dispatched;
                auto patched = serialize_header(hdr_info);
                takx_out.write(reinterpret_cast<const char *>(patched.data()),
                               static_cast<std::streamsize>(patched.size()));
                if (!takx_out) throw std::runtime_error("TAK-X: failed to patch stream header");
                takx_out.seekp(0, std::ios::end);
                if (!takx_out) throw std::runtime_error("TAK-X: failed to seek to end after patching header");
            } else {
                // Non-seekable custom ostream: StreamFooter.SeekTableOffset == 0 is authoritative.
                takx_out.clear();
            }
        }
        takx_out.flush();
        if (!takx_out) throw std::runtime_error("TAK-X: failed to flush output stream");

        if (write_corr) {
            uint64_t corr_st_off = 0;
            if (cfg.write_seek_table) {
                if (corr_seek_entries.size() <= static_cast<size_t>(kMaxSeekTableEntries)) {
                    corr_st_off = corr_bytes_written;
                    auto cst = serialize_seek_table_payload(corr_seek_entries);
                    write_chunk(*corr_out, kChunkSeekTable, cst, corr_bytes_written);
                } else {
                    corr_hdr.flags &= static_cast<uint8_t>(~kFlagHasSeekTable);
                }
            }
            corr_hdr.total_samples = samples_dispatched;
            corr_hdr.total_frames = total_frames;
            corr_hdr.seek_table_offset = corr_st_off;
            corr_hdr.lossy_md5 = md5_digest;
            corr_hdr.orig_md5 = orig_md5_digest;
            auto cf = serialize_corr_footer(corr_hdr);
            corr_out->write(reinterpret_cast<const char *>(cf.data()), static_cast<std::streamsize>(cf.size()));
            if (!(*corr_out)) throw std::runtime_error("TAK-X: failed to write correction footer");
            corr_bytes_written += cf.size();

            if (corr_out != &std::cout) {
                corr_out->seekp(0, std::ios::beg);
                if (*corr_out) {
                    auto ch_patched = serialize_corr_header(corr_hdr);
                    corr_out->write(reinterpret_cast<const char *>(ch_patched.data()),
                                    static_cast<std::streamsize>(ch_patched.size()));
                    if (!(*corr_out)) throw std::runtime_error("TAK-X: failed to patch correction header");
                    corr_out->seekp(0, std::ios::end);
                    if (!(*corr_out)) throw std::runtime_error("TAK-X: failed to seek correction stream to end");
                } else {
                    corr_out->clear();
                }
            }
            corr_out->flush();
            if (!(*corr_out)) throw std::runtime_error("TAK-X: failed to flush correction stream");
        }

        TakxEncodeResult out_res;
        out_res.md5 = md5_digest;
        out_res.orig_md5 = orig_md5_digest;
        out_res.lossy = is_lossy;
        out_res.has_correction = write_corr;
        if (psycho != nullptr) {
            const auto &ps = psycho->stats();
            if (ps.channel_frames > 0) {
                out_res.avg_shift_bits = ps.sum_shift_bits / static_cast<double>(ps.channel_frames);
            }
            if (ps.sum_error_sq > 0.0 && ps.sum_signal_sq > 0.0) {
                out_res.snr_db = 10.0 * takx::det::det_log10(ps.sum_signal_sq / ps.sum_error_sq);
            } else {
                out_res.snr_db = 144.0;
            }
        }
        out_res.exact_file_reconstructible = exact_file;
        out_res.total_samples = samples_dispatched;
        out_res.total_frames = total_frames;
        out_res.input_pcm_bytes = total_pcm_bytes;
        out_res.output_bytes = bytes_written;
        out_res.correction_bytes = corr_bytes_written;
        out_res.avg_decode_macs = (total_frames > 0) ? (sum_macs / static_cast<double>(total_frames)) : 0.0;
        out_res.pitch_subframes = pitch_sf_total;
        out_res.sparse_subframes = sparse_sf_total;
        out_res.nlms_channels = nlms_ch_total;
        out_res.delay_fir_frames = delay_fir_total;
        out_res.enc_work = enc_work_total;
        return out_res;
    }

} // namespace takx
