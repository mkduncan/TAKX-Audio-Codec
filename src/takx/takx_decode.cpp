// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/byte_reader.hpp"
#include "takx/md5.hpp"
#include "takx/worker_pool.hpp"
#include "takx_codec_internal.hpp"
#include "vtable.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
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

    TakxDecodeResult TakxCodec::decode_file(const std::string &takx_path, const std::string &wav_out_path,
                                            const TakxDecodeOptions &opts) {
        std::vector<char> in_io_buf(size_t{512} * 1024u);
        std::ifstream ifs;
        ifs.rdbuf()->pubsetbuf(in_io_buf.data(), static_cast<std::streamsize>(in_io_buf.size()));
        ifs.open(takx_path, std::ios::binary);
        if (!ifs) throw std::runtime_error("TAK-X: cannot open input file: " + takx_path);

        // Peek header flags so lossless .takx files skip filesystem probes for .takxc unless explicitly requested.
        bool is_lossy_hdr = true;
        {
            std::array<uint8_t, kHeaderSize> peek_hdr{};
            if (read_exact(ifs, peek_hdr.data(), peek_hdr.size())) {
                is_lossy_hdr = (peek_hdr[5] & kFlagLossy) != 0u;
            }
            ifs.clear();
            ifs.seekg(0, std::ios::beg);
        }

        // Discover optional .takxc correction sidecar unless -noc is set.
        std::ifstream corr_ifs;
        std::istream *corr_ptr = nullptr;
        if (!opts.ignore_correction && (is_lossy_hdr || opts.require_correction || !opts.correction_file.empty())) {
            std::string const cand = opts.correction_file.empty() ? (takx_path + "c") : opts.correction_file;
            corr_ifs.open(cand, std::ios::binary);
            if (corr_ifs) {
                corr_ptr = &corr_ifs;
            } else if (opts.require_correction || !opts.correction_file.empty()) {
                throw std::runtime_error("TAK-X: required .takxc correction file not found: " + cand);
            }
        }

        if (opts.verify_only) {
            return decode_stream(ifs, nullptr, opts, corr_ptr);
        }

        static std::atomic<uint64_t> tmp_seq{0};
        std::string const write_path =
            wav_out_path + ".takx_tmp_" + std::to_string(++tmp_seq) + "_" +
            std::to_string(static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()));

        struct DecodeCleanupGuard {
            std::filesystem::path p; // made here: while an exception is thrown, there may be no memory for it
            bool committed = false;
            ~DecodeCleanupGuard() noexcept {
                if (!committed && !p.empty()) {
                    std::error_code ec;
                    std::filesystem::remove(p, ec);
                }
            }
        };
        TakxDecodeResult res;
        DecodeCleanupGuard guard{write_path, false};
        {
            std::vector<char> out_io_buf(size_t{512} * 1024u);
            std::ofstream ofs;
            ofs.rdbuf()->pubsetbuf(out_io_buf.data(), static_cast<std::streamsize>(out_io_buf.size()));
            ofs.open(write_path, std::ios::binary | std::ios::trunc);
            if (!ofs) throw std::runtime_error("TAK-X: cannot create output WAV file: " + wav_out_path);
            res = decode_stream(ifs, &ofs, opts, corr_ptr);
            ofs.flush();
            if (!ofs) throw std::runtime_error("TAK-X: failed writing output WAV file: " + wav_out_path);
        }
        std::error_code ec;
        std::filesystem::rename(write_path, wav_out_path, ec);
        if (ec) {
            throw std::runtime_error("TAK-X: failed to finalize output WAV file '" + wav_out_path +
                                     "': " + ec.message());
        }
        guard.committed = true;
        return res;
    }

    TakxDecodeResult TakxCodec::decode_stream(std::istream &takx_in, std::ostream *wav_out,
                                              const TakxDecodeOptions &opts, std::istream *corr_in) {
        bool const is_stdin = (&takx_in == &std::cin);
        bool const is_stdout = (wav_out == &std::cout);

        if (opts.recover_damaged && opts.has_range) {
            throw std::runtime_error("TAK-X: --recover cannot be combined with --seek");
        }
        if (corr_in == nullptr && (opts.require_correction || !opts.correction_file.empty())) {
            throw std::runtime_error("TAK-X: hybrid correction file required (-c) but not available");
        }

        std::array<uint8_t, kHeaderSize> hdr{};
        if (!read_exact(takx_in, hdr.data(), hdr.size())) {
            throw std::runtime_error("TAK-X: truncated container header");
        }
        TakxStreamInfo info = parse_header(hdr);

        CorrHeaderInfo corr_info;
        bool const use_corr = (corr_in != nullptr);
        if (opts.recover_damaged && use_corr) {
            throw std::runtime_error(
                "TAK-X: --recover is not supported with hybrid .takxc sidecars (pass -noc to recover the main stream)");
        }
        std::vector<uint8_t> corr_wave_head;
        std::vector<uint8_t> corr_wave_tail;
        if (use_corr) {
            std::array<uint8_t, kCorrHeaderSize> chdr{};
            if (!read_exact(*corr_in, chdr.data(), chdr.size())) {
                throw std::runtime_error("TAK-X: truncated .takxc correction header");
            }
            corr_info = parse_corr_header(chdr);
            if (corr_info.orig_format != info.format || corr_info.channels != info.channels ||
                corr_info.sample_rate != info.sample_rate) {
                throw std::runtime_error("TAK-X: .takxc correction stream format does not match .takx stream");
            }
        }

        // Fast O(1) seek-table range decode when --seek is requested on a seekable file.
        if (opts.has_range && !is_stdin) {
            takx_in.seekg(0, std::ios::end);
            std::streamoff const fsize = takx_in.tellg();
            if (fsize < static_cast<std::streamoff>(kHeaderSize + kFooterSize)) {
                throw std::runtime_error("TAK-X: truncated file (missing footer)");
            }
            uint64_t const last = static_cast<uint64_t>(fsize) - kFooterSize;
            uint64_t const footer_at =
                find_stream_footer(read_at_from(takx_in), static_cast<uint64_t>(fsize)).value_or(last);
            takx_in.clear();
            takx_in.seekg(static_cast<std::streamoff>(footer_at), std::ios::beg);
            std::array<uint8_t, kFooterSize> fbytes{};
            if (!read_exact(takx_in, fbytes.data(), fbytes.size())) {
                throw std::runtime_error("TAK-X: failed to read footer");
            }
            parse_footer_bytes(fbytes, info);
            info.trailing_bytes = last - footer_at;

            uint64_t const range_start = std::min(opts.start_sample, info.total_samples);
            uint64_t const range_end =
                opts.has_end_sample ? std::min(opts.end_sample, info.total_samples) : info.total_samples;
            if (range_end < range_start) {
                throw std::runtime_error("TAK-X: --seek end sample is before start sample");
            }
            uint64_t const want_samples = range_end - range_start;

            bool jumped = false;
            if (info.has_seek_table && info.seek_table_offset >= kHeaderSize && static_cast<uint64_t>(fsize) >= 13ULL &&
                info.seek_table_offset < static_cast<uint64_t>(fsize) - 13ULL) {
                takx_in.seekg(static_cast<std::streamoff>(info.seek_table_offset), std::ios::beg);
                uint8_t chdr[9]{};
                if (read_exact(takx_in, chdr, 9u) && chdr[0] == kChunkSeekTable) {
                    uint64_t const plen = read_u64(chdr + 1u);
                    if (plen <= kMaxFrameChunkBytes) {
                        std::vector<uint8_t> st_buf;
                        uint8_t crc_b[4]{};
                        if (read_chunk_payload(takx_in, plen, st_buf) && read_exact(takx_in, crc_b, 4u) &&
                            detail::crc32_chunk(kChunkSeekTable, plen, st_buf.data()) == read_u32(crc_b)) {
                            try {
                                parse_seek_table_payload(st_buf, info.seek_table);
                            } catch (const std::exception &) {
                                info.seek_table.clear();
                            }
                            if (!info.seek_table.empty()) {
                                auto it = std::upper_bound(info.seek_table.begin(), info.seek_table.end(), range_start,
                                                           [](uint64_t target, const SeekEntry &se) {
                                                               return target < se.start_sample + se.n_samples;
                                                           });
                                if (it != info.seek_table.end()) {
                                    takx_in.seekg(static_cast<std::streamoff>(it->file_offset), std::ios::beg);
                                    jumped = true;
                                } else {
                                    jumped = true;
                                    takx_in.seekg(static_cast<std::streamoff>(footer_at), std::ios::beg);
                                }
                            }
                        }
                    }
                }
            }
            if (!jumped) {
                takx_in.clear();
                takx_in.seekg(static_cast<std::streamoff>(kHeaderSize), std::ios::beg);
            }

            // Also jump in .takxc if hybrid correction is active and seekable.
            if (use_corr && corr_in != &std::cin) {
                corr_in->seekg(0, std::ios::end);
                std::streamoff const cfsize = corr_in->tellg();
                if (cfsize < static_cast<std::streamoff>(kCorrHeaderSize + kCorrFooterSize)) {
                    throw std::runtime_error("TAK-X: truncated .takxc file");
                }
                corr_in->seekg(cfsize - static_cast<std::streamoff>(kCorrFooterSize), std::ios::beg);
                std::array<uint8_t, kCorrFooterSize> cfbytes{};
                if (!read_exact(*corr_in, cfbytes.data(), cfbytes.size())) {
                    throw std::runtime_error("TAK-X: failed to read .takxc footer");
                }
                parse_corr_footer(cfbytes, corr_info);
                bool const main_md5_nonzero =
                    std::any_of(info.md5.begin(), info.md5.end(), [](uint8_t b) { return b != 0u; });
                if ((info.has_md5 || main_md5_nonzero) && corr_info.lossy_md5 != info.md5) {
                    throw std::runtime_error("TAK-X: .takxc lossy MD5 mismatch (wrong correction file)");
                }
                bool cjumped = false;
                if ((corr_info.flags & kFlagHasSeekTable) != 0u && corr_info.seek_table_offset >= kCorrHeaderSize &&
                    static_cast<uint64_t>(cfsize) >= 13ULL &&
                    corr_info.seek_table_offset < static_cast<uint64_t>(cfsize) - 13ULL) {
                    corr_in->seekg(static_cast<std::streamoff>(corr_info.seek_table_offset), std::ios::beg);
                    uint8_t cshdr[9]{};
                    if (read_exact(*corr_in, cshdr, 9u) && cshdr[0] == kChunkSeekTable) {
                        uint64_t const cplen = read_u64(cshdr + 1u);
                        if (cplen <= kMaxFrameChunkBytes) {
                            std::vector<uint8_t> cst_buf;
                            uint8_t ccrc[4]{};
                            if (read_chunk_payload(*corr_in, cplen, cst_buf) && read_exact(*corr_in, ccrc, 4u) &&
                                detail::crc32_chunk(kChunkSeekTable, cplen, cst_buf.data()) == read_u32(ccrc)) {
                                std::vector<SeekEntry> ctable;
                                try {
                                    parse_seek_table_payload(cst_buf, ctable);
                                } catch (const std::exception &) {
                                    ctable.clear();
                                }
                                auto cit = std::upper_bound(ctable.begin(), ctable.end(), range_start,
                                                            [](uint64_t target, const SeekEntry &se) {
                                                                return target < se.start_sample + se.n_samples;
                                                            });
                                if (cit != ctable.end()) {
                                    corr_in->seekg(static_cast<std::streamoff>(cit->file_offset), std::ios::beg);
                                    cjumped = true;
                                }
                            }
                        }
                    }
                }
                if (!cjumped) {
                    corr_in->clear();
                    corr_in->seekg(static_cast<std::streamoff>(kCorrHeaderSize), std::ios::beg);
                }
            }

            if (!opts.verify_only && wav_out != nullptr) {
                auto wh = build_wav_header(info, want_samples, false);
                wav_out->write(reinterpret_cast<const char *>(wh.data()), static_cast<std::streamsize>(wh.size()));
            }

            auto read_next_corr_frame = [&](uint64_t exp_start, uint32_t exp_n, std::vector<uint8_t> &cpayload) {
                while (true) {
                    int const ct = corr_in->get();
                    if (ct == EOF || static_cast<uint8_t>(ct) == kChunkFooter) {
                        throw std::runtime_error("TAK-X: missing correction frame during --seek");
                    }
                    uint8_t clen_b[8]{};
                    if (!read_exact(*corr_in, clen_b, 8u)) throw std::runtime_error("TAK-X: truncated .takxc chunk");
                    uint64_t const cplen = read_u64(clen_b);
                    uint8_t const ctype = static_cast<uint8_t>(ct);
                    if (ctype != kChunkCorrFrame) {
                        uint64_t const max_allowed =
                            (ctype == kChunkWaveMeta) ? kMaxMetaChunkBytes : kMaxFrameChunkBytes;
                        if (cplen > max_allowed) {
                            throw std::runtime_error("TAK-X: oversized .takxc chunk during --seek");
                        }
                        if (ctype != kChunkWaveMeta && ctype != kChunkSeekTable && ctype != kChunkTags) {
                            throw std::runtime_error("TAK-X: unknown .takxc chunk type during --seek");
                        }
                        std::vector<uint8_t> skip_body;
                        uint8_t skip_crc[4]{};
                        if (!read_chunk_payload(*corr_in, cplen, skip_body) || !read_exact(*corr_in, skip_crc, 4u)) {
                            throw std::runtime_error("TAK-X: truncated .takxc chunk during --seek");
                        }
                        if (detail::crc32_chunk(ctype, cplen, skip_body.data()) != read_u32(skip_crc)) {
                            throw std::runtime_error("TAK-X: .takxc chunk CRC-32 mismatch during --seek");
                        }
                        continue;
                    }
                    if (cplen > kMaxFrameChunkBytes) {
                        throw std::runtime_error("TAK-X: invalid .takxc frame size");
                    }
                    uint8_t ccrc[4]{};
                    if (!read_chunk_payload(*corr_in, cplen, cpayload) || !read_exact(*corr_in, ccrc, 4u)) {
                        throw std::runtime_error("TAK-X: truncated .takxc frame body");
                    }
                    if (detail::crc32_chunk(ctype, cplen, cpayload.data()) != read_u32(ccrc)) {
                        throw std::runtime_error("TAK-X: .takxc frame CRC-32 mismatch");
                    }
                    if (cplen < 12ULL) {
                        throw std::runtime_error("TAK-X: invalid .takxc frame size");
                    }
                    uint64_t const cs = read_u64(cpayload.data());
                    uint32_t const cn = read_u32(cpayload.data() + 8u);
                    if (cs + cn <= range_start) continue;
                    if (cs != exp_start || cn != exp_n) {
                        throw std::runtime_error("TAK-X: .takxc frame sample alignment mismatch");
                    }
                    return;
                }
            };

            TakxDecodeResult res;
            res.info = info;
            res.used_correction = use_corr;
            std::vector<uint8_t> pcm_buf;
            std::vector<uint8_t> corr_payload;
            std::vector<std::vector<int64_t>> int_planar;
            std::vector<std::vector<uint32_t>> f32_bits;
            std::vector<std::vector<uint64_t>> f64_bits;

            bool started_range = false;
            uint64_t expected_next_sample = 0;

            while (res.decoded_samples < want_samples) {
                int const ctype = takx_in.get();
                if (ctype == EOF || static_cast<uint8_t>(ctype) == kChunkFooter) break;
                uint8_t len_b[8]{};
                if (!read_exact(takx_in, len_b, 8u)) throw std::runtime_error("TAK-X: truncated chunk length");
                uint64_t const plen = read_u64(len_b);
                uint8_t const type = static_cast<uint8_t>(ctype);

                if (type != kChunkAudioFrame) {
                    uint64_t const max_allowed = (type == kChunkWaveMeta) ? kMaxMetaChunkBytes : kMaxFrameChunkBytes;
                    if (plen > max_allowed) throw std::runtime_error("TAK-X: oversized chunk");
                    if (type != kChunkWaveMeta && type != kChunkSeekTable && type != kChunkTags) {
                        throw std::runtime_error("TAK-X: unknown container chunk type");
                    }
                    std::vector<uint8_t> skip_body;
                    uint8_t skip_crc[4]{};
                    if (!read_chunk_payload(takx_in, plen, skip_body) || !read_exact(takx_in, skip_crc, 4u)) {
                        throw std::runtime_error("TAK-X: truncated chunk body or CRC");
                    }
                    if (detail::crc32_chunk(type, plen, skip_body.data()) != read_u32(skip_crc)) {
                        throw std::runtime_error("TAK-X: chunk CRC-32 mismatch");
                    }
                    continue;
                }
                if (plen > kMaxFrameChunkBytes) {
                    throw std::runtime_error("TAK-X: invalid audio frame chunk size");
                }
                std::vector<uint8_t> payload;
                uint8_t crc_b[4]{};
                if (!read_chunk_payload(takx_in, plen, payload) || !read_exact(takx_in, crc_b, 4u)) {
                    throw std::runtime_error("TAK-X: truncated audio frame chunk");
                }
                if (detail::crc32_chunk(type, plen, payload.data()) != read_u32(crc_b)) {
                    throw std::runtime_error("TAK-X: audio frame CRC-32 mismatch");
                }
                if (plen < 12ULL) {
                    throw std::runtime_error("TAK-X: invalid audio frame chunk size");
                }
                uint64_t const f_start = read_u64(payload.data());
                uint32_t const f_n = read_u32(payload.data() + 8u);
                if (f_n == 0 || f_n > kMaxFrameSamples) throw std::runtime_error("TAK-X: invalid frame sample count");
                uint64_t const f_end = f_start + f_n;
                if (f_end <= range_start) continue;
                if (!started_range) {
                    if (f_start > range_start) {
                        throw std::runtime_error("TAK-X: seek range missed start sample");
                    }
                    started_range = true;
                    expected_next_sample = f_start;
                }
                if (f_start != expected_next_sample) {
                    throw std::runtime_error("TAK-X: non-contiguous frame sample index");
                }
                expected_next_sample = f_end;
                if (f_start >= range_end) break;

                if (use_corr) {
                    read_next_corr_frame(f_start, f_n, corr_payload);
                }

                int const slice_lo = static_cast<int>(std::max(f_start, range_start) - f_start);
                int const slice_hi = static_cast<int>(std::min(f_end, range_end) - f_start);
                int const slice_n = slice_hi - slice_lo;

                auto fspan = std::span<const uint8_t>(payload).subspan(12u);
                if (info.format == SampleFormat::Float32) {
                    detail::decode_float32_frame(fspan, info.channels, static_cast<int>(f_n), f32_bits);
                    if (use_corr) {
                        apply_correction_float32(std::span<const uint8_t>(corr_payload).subspan(12u), info.channels,
                                                 static_cast<int>(f_n), f32_bits);
                    }
                    pack_pcm_float32(f32_bits, info.channels, slice_lo, slice_n, pcm_buf);
                } else if (info.format == SampleFormat::Float64) {
                    detail::decode_float64_frame(fspan, info.channels, static_cast<int>(f_n), f64_bits);
                    if (use_corr) {
                        apply_correction_float64(std::span<const uint8_t>(corr_payload).subspan(12u), info.channels,
                                                 static_cast<int>(f_n), f64_bits);
                    }
                    pack_pcm_float64(f64_bits, info.channels, slice_lo, slice_n, pcm_buf);
                } else {
                    detail::decode_int_frame(fspan, info.channels, static_cast<int>(f_n), int_planar);
                    if (use_corr) {
                        std::vector<uint8_t> lossy_check_buf;
                        pack_pcm_int(int_planar, info.format, info.channels, 0, static_cast<int>(f_n), lossy_check_buf);
                        apply_correction_int(std::span<const uint8_t>(corr_payload).subspan(12u), info.channels,
                                             static_cast<int>(f_n), int_planar);
                    }
                    pack_pcm_int(int_planar, info.format, info.channels, slice_lo, slice_n, pcm_buf);
                }
                if (!opts.verify_only && wav_out != nullptr && !pcm_buf.empty()) {
                    wav_out->write(reinterpret_cast<const char *>(pcm_buf.data()),
                                   static_cast<std::streamsize>(pcm_buf.size()));
                    if (!(*wav_out)) throw std::runtime_error("TAK-X: output write error");
                }
                res.decoded_samples += static_cast<uint64_t>(slice_n);
                res.decoded_frames++;
                if (opts.progress) opts.progress(res.decoded_samples, want_samples);
            }

            if (res.decoded_samples != want_samples) {
                throw std::runtime_error("TAK-X: truncated stream before end of seek range");
            }
            if (wav_out != nullptr) {
                wav_out->flush();
                if (!(*wav_out)) throw std::runtime_error("TAK-X: output flush error");
            }
            return res;
        }

        // Pre-scan correction metadata chunks if .takxc is attached.
        bool has_corr_wave_meta = false;
        if (use_corr) {
            while (true) {
                int const ct = corr_in->peek();
                if (ct == EOF) break;
                uint8_t const ctype = static_cast<uint8_t>(ct);
                if (ctype != kChunkWaveMeta) break;
                (void)corr_in->get();
                uint8_t clen_b[8]{};
                if (!read_exact(*corr_in, clen_b, 8u)) throw std::runtime_error("TAK-X: truncated .takxc WaveMeta");
                uint64_t const cplen = read_u64(clen_b);
                if (cplen < 16ULL || cplen > kMaxMetaChunkBytes)
                    throw std::runtime_error("TAK-X: invalid .takxc WaveMeta");
                std::vector<uint8_t> cp;
                uint8_t ccrc[4]{};
                if (!read_chunk_payload(*corr_in, cplen, cp) || !read_exact(*corr_in, ccrc, 4u)) {
                    throw std::runtime_error("TAK-X: truncated .takxc WaveMeta body");
                }
                if (detail::crc32_chunk(ctype, cplen, cp.data()) != read_u32(ccrc)) {
                    throw std::runtime_error("TAK-X: .takxc WaveMeta CRC-32 mismatch");
                }
                ByteReader wm(cp);
                uint64_t const hlen = wm.read_u64_le("TAK-X: malformed .takxc WaveMeta");
                uint64_t const tlen = wm.read_u64_le("TAK-X: malformed .takxc WaveMeta");
                if (hlen > wm.remaining() || tlen != wm.remaining() - hlen) {
                    throw std::runtime_error("TAK-X: malformed .takxc WaveMeta");
                }
                auto hspan = wm.read_span_u64(hlen, "TAK-X: malformed .takxc WaveMeta");
                auto tspan = wm.read_span_u64(tlen, "TAK-X: malformed .takxc WaveMeta");
                corr_wave_head.assign(hspan.begin(), hspan.end());
                corr_wave_tail.assign(tspan.begin(), tspan.end());
                has_corr_wave_meta = true;
            }
        }

        // Helper (S7): validate payload of non-frame metadata chunks appearing inside .takxc.
        std::map<std::string, std::string> corr_tags;
        auto validate_corr_meta_payload = [&](uint8_t ctype, std::span<const uint8_t> body) {
            if (ctype == kChunkWaveMeta) {
                if (body.size() < 16u) throw std::runtime_error("TAK-X: malformed .takxc WaveMeta");
                ByteReader wm(body);
                uint64_t const hlen = wm.read_u64_le("TAK-X: malformed .takxc WaveMeta");
                uint64_t const tlen = wm.read_u64_le("TAK-X: malformed .takxc WaveMeta");
                if (hlen > wm.remaining() || tlen != wm.remaining() - hlen) {
                    throw std::runtime_error("TAK-X: malformed .takxc WaveMeta");
                }
            } else if (ctype == kChunkTags) {
                parse_tags_payload(body, corr_tags);
            } else if (ctype == kChunkSeekTable) {
                std::vector<SeekEntry> tmp_st;
                parse_seek_table_payload(body, tmp_st);
            }
        };

        // Full sequential O(frame)-RAM streaming decode (parallelized across WorkerPool).
        int num_threads = opts.threads;
        if (opts.recover_damaged) {
            num_threads = 1;
        } else if (num_threads <= 0) {
            if (info.total_samples > 0 && info.total_samples <= 32768ULL) {
                num_threads = 1;
            } else {
                unsigned int const hc = std::thread::hardware_concurrency();
                num_threads = static_cast<int>(std::clamp(hc == 0u ? 1u : hc, 1u, 16u));
            }
        } else {
            num_threads = std::min(num_threads, 64);
        }
        std::unique_ptr<takx::WorkerPool> pool;
        if (num_threads > 1) {
            pool = std::make_unique<takx::WorkerPool>(static_cast<size_t>(num_threads));
        }
        size_t const max_in_flight = (pool != nullptr) ? static_cast<size_t>(num_threads * 2) : 1u;

        // Best-effort SeekTable pre-probe for recovery resync when chunk framing is corrupted.
        std::vector<SeekEntry> recovery_seek_table;
        uint64_t recovery_file_size = 0ULL;
        if (opts.recover_damaged && !is_stdin) {
            try {
                takx_in.seekg(0, std::ios::end);
                std::streamoff const fsize = takx_in.tellg();
                if (fsize >= static_cast<std::streamoff>(kHeaderSize + kFooterSize)) {
                    recovery_file_size = static_cast<uint64_t>(fsize);
                    uint64_t const footer_at = find_stream_footer(read_at_from(takx_in), recovery_file_size)
                                                   .value_or(recovery_file_size - kFooterSize);
                    takx_in.clear();
                    takx_in.seekg(static_cast<std::streamoff>(footer_at), std::ios::beg);
                    std::array<uint8_t, kFooterSize> pfbytes{};
                    if (read_exact(takx_in, pfbytes.data(), pfbytes.size())) {
                        TakxStreamInfo probe_info = info;
                        parse_footer_bytes(pfbytes, probe_info);
                        if (probe_info.has_seek_table && probe_info.seek_table_offset >= kHeaderSize &&
                            recovery_file_size >= 13ULL && probe_info.seek_table_offset < recovery_file_size - 13ULL) {
                            takx_in.seekg(static_cast<std::streamoff>(probe_info.seek_table_offset), std::ios::beg);
                            uint8_t shdr[9]{};
                            if (read_exact(takx_in, shdr, 9u) && shdr[0] == kChunkSeekTable) {
                                uint64_t const splen = read_u64(shdr + 1u);
                                if (splen <= kMaxFrameChunkBytes) {
                                    std::vector<uint8_t> st_buf;
                                    uint8_t scrc[4]{};
                                    if (read_chunk_payload(takx_in, splen, st_buf) && read_exact(takx_in, scrc, 4u) &&
                                        detail::crc32_chunk(kChunkSeekTable, splen, st_buf.data()) == read_u32(scrc)) {
                                        parse_seek_table_payload(st_buf, recovery_seek_table);
                                    }
                                }
                            }
                        }
                    }
                }
            } catch (const std::exception &) {
                recovery_seek_table.clear();
            }
            takx_in.clear();
            takx_in.seekg(static_cast<std::streamoff>(kHeaderSize), std::ios::beg);
        }

        bool wrote_wav_header = false;
        bool synthesized_header = false;
        bool synthesized_header_is_rf64 = false;
        size_t synthesized_header_size = 0;
        uint64_t synthesized_header_samples = 0;
        bool has_main_wave_meta = false;
        std::vector<uint8_t> main_wave_head;
        std::vector<uint8_t> main_wave_tail;
        std::vector<uint8_t> meta_tail;

        auto ensure_output_header = [&]() {
            if (opts.verify_only || wav_out == nullptr || wrote_wav_header) return;
            // S2 & S3: .takxc WaveMeta takes precedence when present (even with head_len == 0),
            // falling back to main .takx WaveMeta when .takxc carries none.
            if (!opts.recover_damaged && use_corr && opts.restore_wave_meta &&
                (corr_info.flags & kFlagExactFile) != 0u && !opts.has_range && has_corr_wave_meta) {
                if (!corr_wave_head.empty()) {
                    wav_out->write(reinterpret_cast<const char *>(corr_wave_head.data()),
                                   static_cast<std::streamsize>(corr_wave_head.size()));
                    if (!(*wav_out)) throw std::runtime_error("TAK-X: failed to write restored WAV header");
                }
                meta_tail = corr_wave_tail;
                wrote_wav_header = true;
                return;
            }
            if (!opts.recover_damaged && opts.restore_wave_meta && info.exact_file_reconstructible && !opts.has_range &&
                has_main_wave_meta) {
                if (!main_wave_head.empty()) {
                    wav_out->write(reinterpret_cast<const char *>(main_wave_head.data()),
                                   static_cast<std::streamsize>(main_wave_head.size()));
                    if (!(*wav_out)) throw std::runtime_error("TAK-X: failed to write restored WAV header");
                }
                meta_tail = main_wave_tail;
                wrote_wav_header = true;
                return;
            }
            synthesized_header_samples = info.total_samples;
            auto wh = build_wav_header(info, synthesized_header_samples, false);
            wav_out->write(reinterpret_cast<const char *>(wh.data()), static_cast<std::streamsize>(wh.size()));
            if (!(*wav_out)) throw std::runtime_error("TAK-X: failed to write WAV header");
            wrote_wav_header = true;
            synthesized_header = true;
            synthesized_header_is_rf64 = (wh.size() >= 4u && wh[0] == 'R' && wh[1] == 'F');
            synthesized_header_size = wh.size();
        };

        struct DecodedFrameJobResult {
            uint64_t f_start = 0;
            uint32_t f_n = 0;
            std::vector<uint8_t> lossy_pcm;
            std::vector<uint8_t> final_pcm;
        };

        std::deque<std::future<DecodedFrameJobResult>> in_flight;
        takx::Md5 main_md5_ctx;
        takx::Md5 restored_md5_ctx;

        TakxDecodeResult res;
        res.used_correction = use_corr;
        bool saw_footer = false;
        std::shared_ptr<const detail::ValueTable> vtab;
        bool saw_audio_frame = false;
        uint64_t expected_next_sample = 0;
        uint64_t written_range_samples = 0;

        auto consume_decoded = [&](DecodedFrameJobResult &&dj) {
            if (use_corr) {
                main_md5_ctx.update(dj.lossy_pcm.data(), dj.lossy_pcm.size());
                restored_md5_ctx.update(dj.final_pcm.data(), dj.final_pcm.size());
            } else if (opts.verify_md5 && info.has_md5 && res.damaged_frames == 0 && !res.stream_damaged) {
                main_md5_ctx.update(dj.final_pcm.data(), dj.final_pcm.size());
            }

            if (!opts.verify_only && wav_out != nullptr) {
                ensure_output_header();
                if (opts.has_range) {
                    uint64_t const f_end = dj.f_start + dj.f_n;
                    uint64_t const r_end = opts.has_end_sample ? opts.end_sample : std::numeric_limits<uint64_t>::max();
                    if (f_end > opts.start_sample && dj.f_start < r_end) {
                        uint64_t const lo = std::max(dj.f_start, opts.start_sample) - dj.f_start;
                        uint64_t const hi = std::min(f_end, r_end) - dj.f_start;
                        size_t const ba =
                            static_cast<size_t>(info.channels) * static_cast<size_t>(info.bits_per_sample / 8u);
                        wav_out->write(reinterpret_cast<const char *>(dj.final_pcm.data() + lo * ba),
                                       static_cast<std::streamsize>((hi - lo) * ba));
                        if (!(*wav_out)) throw std::runtime_error("TAK-X: output PCM write error");
                        written_range_samples += (hi - lo);
                    }
                } else {
                    wav_out->write(reinterpret_cast<const char *>(dj.final_pcm.data()),
                                   static_cast<std::streamsize>(dj.final_pcm.size()));
                    if (!(*wav_out)) throw std::runtime_error("TAK-X: output PCM write error");
                }
            }
            res.decoded_samples += dj.f_n;
            res.decoded_frames++;
            if (opts.progress) opts.progress(res.decoded_samples, info.total_samples);
        };

        auto drain_decoded = [&]() {
            DecodedFrameJobResult dj = in_flight.front().get();
            in_flight.pop_front();
            consume_decoded(std::move(dj));
        };

        std::vector<uint8_t> silence_chunk;
        auto emit_silence = [&](uint64_t start_sample, uint64_t count, const std::string &reason) {
            size_t const frame_bytes =
                static_cast<size_t>(info.channels) * static_cast<size_t>(info.bits_per_sample / 8u);
            if (frame_bytes > 0u && count > 0ULL) {
                uint8_t const fill_byte = (info.format == SampleFormat::Int8) ? 0x80u : 0x00u;
                size_t const max_chunk_frames = std::max<size_t>(1u, size_t{65536} / frame_bytes);
                size_t const want_buf_bytes =
                    static_cast<size_t>(std::min<uint64_t>(count, static_cast<uint64_t>(max_chunk_frames))) *
                    frame_bytes;
                if (silence_chunk.size() < want_buf_bytes ||
                    (!silence_chunk.empty() && silence_chunk[0] != fill_byte)) {
                    silence_chunk.assign(want_buf_bytes, fill_byte);
                }
                if (!opts.verify_only && wav_out != nullptr) {
                    ensure_output_header();
                    uint64_t rem = count;
                    while (rem > 0ULL) {
                        size_t const batch = static_cast<size_t>(std::min<uint64_t>(rem, max_chunk_frames));
                        wav_out->write(reinterpret_cast<const char *>(silence_chunk.data()),
                                       static_cast<std::streamsize>(batch * frame_bytes));
                        if (!(*wav_out)) throw std::runtime_error("TAK-X: output PCM write error");
                        rem -= batch;
                    }
                }
            }
            res.decoded_samples += count;
            res.decoded_frames++;
            res.damaged_frames++;
            res.lost_samples += count;
            res.stream_damaged = true;
            if (res.lost_ranges.size() < 1024u) {
                res.lost_ranges.push_back(LostRange{start_sample, count, reason});
            }
        };

        auto resync_via_seek_table = [&](std::streamoff failed_off, const std::string &reason) -> bool {
            if (!opts.recover_damaged || is_stdin || recovery_seek_table.empty()) return false;
            auto it = std::lower_bound(recovery_seek_table.begin(), recovery_seek_table.end(), expected_next_sample,
                                       [](const SeekEntry &se, uint64_t target) { return se.start_sample < target; });
            if (it == recovery_seek_table.end()) return false;
            if (it->n_samples == 0u || it->n_samples > kMaxFrameSamples) return false;
            uint64_t const gap = it->start_sample - expected_next_sample;
            if (gap > static_cast<uint64_t>(kMaxFrameSamples) * 16ULL) return false;
            uint64_t const loss = gap + static_cast<uint64_t>(it->n_samples);
            if (loss == 0ULL) return false;
            emit_silence(expected_next_sample, loss, reason);
            expected_next_sample = it->start_sample + static_cast<uint64_t>(it->n_samples);

            auto next_it = it + 1;
            if (next_it == recovery_seek_table.end()) {
                return false;
            }
            uint64_t const next_off = next_it->file_offset;
            if (next_off < kHeaderSize || (failed_off >= 0 && next_off <= static_cast<uint64_t>(failed_off)) ||
                (recovery_file_size > 0ULL && next_off >= recovery_file_size)) {
                return false;
            }
            takx_in.clear();
            takx_in.seekg(static_cast<std::streamoff>(next_off), std::ios::beg);
            return static_cast<bool>(takx_in);
        };

        auto read_seq_corr_frame = [&](uint64_t exp_start, uint32_t exp_n, std::vector<uint8_t> &cpayload) {
            while (true) {
                int const ct = corr_in->get();
                if (ct == EOF || static_cast<uint8_t>(ct) == kChunkFooter) {
                    throw std::runtime_error("TAK-X: .takxc truncated before matching audio frame");
                }
                uint8_t clen_b[8]{};
                if (!read_exact(*corr_in, clen_b, 8u)) throw std::runtime_error("TAK-X: truncated .takxc chunk length");
                uint64_t const cplen = read_u64(clen_b);
                uint8_t const ctype = static_cast<uint8_t>(ct);
                uint64_t const max_allowed = (ctype == kChunkWaveMeta) ? kMaxMetaChunkBytes : kMaxFrameChunkBytes;
                if (cplen > max_allowed) throw std::runtime_error("TAK-X: oversized .takxc chunk");
                std::vector<uint8_t> body;
                uint8_t ccrc_b[4]{};
                if (!read_chunk_payload(*corr_in, cplen, body) || !read_exact(*corr_in, ccrc_b, 4u)) {
                    throw std::runtime_error("TAK-X: truncated .takxc chunk body");
                }
                if (ctype != kChunkCorrFrame) {
                    if (ctype != kChunkWaveMeta && ctype != kChunkSeekTable && ctype != kChunkTags) {
                        throw std::runtime_error("TAK-X: unknown .takxc chunk type");
                    }
                    if (detail::crc32_chunk(ctype, cplen, body.data()) != read_u32(ccrc_b)) {
                        throw std::runtime_error("TAK-X: .takxc chunk CRC-32 mismatch");
                    }
                    validate_corr_meta_payload(ctype, body);
                    continue;
                }
                if (detail::crc32_chunk(kChunkCorrFrame, cplen, body.data()) != read_u32(ccrc_b)) {
                    throw std::runtime_error("TAK-X: .takxc correction frame CRC-32 mismatch");
                }
                if (cplen < 12ULL) throw std::runtime_error("TAK-X: .takxc frame chunk too small");
                if (read_u64(body.data()) != exp_start || read_u32(body.data() + 8u) != exp_n) {
                    throw std::runtime_error("TAK-X: .takxc frame alignment mismatch");
                }
                cpayload = std::move(body);
                return;
            }
        };

        while (true) {
            std::streamoff const chunk_offset = (opts.recover_damaged && !is_stdin)
                                                    ? static_cast<std::streamoff>(takx_in.tellg())
                                                    : static_cast<std::streamoff>(-1);
            int const ctype = takx_in.get();
            if (ctype == EOF) break;
            uint8_t const type = static_cast<uint8_t>(ctype);

            if (type == kChunkFooter) {
                std::array<uint8_t, kFooterSize> fbytes{};
                fbytes[0] = kChunkFooter;
                if (!read_exact(takx_in, fbytes.data() + 1u, kFooterSize - 1u)) {
                    if (opts.recover_damaged) {
                        res.stream_damaged = true;
                        break;
                    }
                    throw std::runtime_error("TAK-X: truncated stream footer");
                }
                if (opts.recover_damaged) {
                    try {
                        parse_footer_bytes(fbytes, info);
                        saw_footer = true;
                    } catch (const std::exception &) {
                        res.stream_damaged = true;
                    }
                } else {
                    parse_footer_bytes(fbytes, info);
                    saw_footer = true;
                }
                break;
            }

            uint8_t len_b[8]{};
            if (!read_exact(takx_in, len_b, 8u)) {
                if (opts.recover_damaged) {
                    if (resync_via_seek_table(chunk_offset, "truncated chunk length")) continue;
                    res.stream_damaged = true;
                    break;
                }
                throw std::runtime_error("TAK-X: truncated chunk length");
            }
            uint64_t const plen = read_u64(len_b);

            uint64_t const max_allowed = (type == kChunkWaveMeta) ? kMaxMetaChunkBytes : kMaxFrameChunkBytes;
            if (plen > max_allowed) {
                if (opts.recover_damaged) {
                    if (resync_via_seek_table(chunk_offset, "oversized chunk")) continue;
                    res.stream_damaged = true;
                    break;
                }
                throw std::runtime_error("TAK-X: chunk length exceeds safety limit");
            }

            std::vector<uint8_t> payload;
            uint8_t crc_b[4]{};
            if (!read_chunk_payload(takx_in, plen, payload) || !read_exact(takx_in, crc_b, 4u)) {
                if (opts.recover_damaged) {
                    if (resync_via_seek_table(chunk_offset, "truncated chunk body or CRC")) continue;
                    res.stream_damaged = true;
                    break;
                }
                throw std::runtime_error("TAK-X: truncated chunk body or CRC");
            }
            uint32_t const stored_crc = read_u32(crc_b);

            if (type != kChunkAudioFrame) {
                if (opts.recover_damaged) {
                    bool const known_meta = (type == kChunkWaveMeta || type == kChunkTags || type == kChunkSeekTable);
                    if (chunk_offset >= 0) {
                        bool const at_known_frame = std::any_of(
                            recovery_seek_table.begin(), recovery_seek_table.end(),
                            [&](const SeekEntry &se) { return se.file_offset == static_cast<uint64_t>(chunk_offset); });
                        if (at_known_frame) {
                            if (resync_via_seek_table(chunk_offset, "corrupt chunk type at frame boundary")) continue;
                            res.stream_damaged = true;
                            break;
                        }
                    }
                    if (!known_meta) {
                        if (resync_via_seek_table(chunk_offset, "corrupt chunk type")) continue;
                        res.stream_damaged = true;
                        break;
                    }
                    if (detail::crc32_chunk(type, plen, payload.data()) != stored_crc) {
                        res.stream_damaged = true;
                        continue;
                    }
                    try {
                        if (type == kChunkWaveMeta) {
                            if (plen < 16ULL) {
                                res.stream_damaged = true;
                            } else {
                                ByteReader wm(payload);
                                uint64_t const hlen = wm.read_u64_le("TAK-X: truncated WaveMeta header");
                                uint64_t const tlen = wm.read_u64_le("TAK-X: truncated WaveMeta header");
                                if (hlen > wm.remaining() || tlen != wm.remaining() - hlen) {
                                    res.stream_damaged = true;
                                }
                            }
                        } else if (type == kChunkTags) {
                            parse_tags_payload(payload, info.tags);
                        } else if (type == kChunkSeekTable) {
                            parse_seek_table_payload(payload, info.seek_table);
                        }
                    } catch (const std::exception &) {
                        res.stream_damaged = true;
                    }
                    continue;
                }

                if (detail::crc32_chunk(type, plen, payload.data()) != stored_crc) {
                    throw std::runtime_error("TAK-X: chunk CRC-32 mismatch");
                }
                if (type == kChunkWaveMeta) {
                    if (plen < 16ULL) throw std::runtime_error("TAK-X: truncated WaveMeta header");
                    ByteReader wm(payload);
                    uint64_t const hlen = wm.read_u64_le("TAK-X: truncated WaveMeta header");
                    uint64_t const tlen = wm.read_u64_le("TAK-X: truncated WaveMeta header");
                    if (hlen > wm.remaining() || tlen != wm.remaining() - hlen) {
                        throw std::runtime_error("TAK-X: malformed WaveMeta sizes");
                    }
                    auto hspan = wm.read_span_u64(hlen, "TAK-X: malformed WaveMeta sizes");
                    auto tspan = wm.read_span_u64(tlen, "TAK-X: malformed WaveMeta sizes");

                    if (!saw_audio_frame) {
                        main_wave_head.assign(hspan.begin(), hspan.end());
                        main_wave_tail.assign(tspan.begin(), tspan.end());
                        has_main_wave_meta = true;
                    }
                } else if (type == kChunkTags) {
                    parse_tags_payload(payload, info.tags);
                } else if (type == kChunkSeekTable) {
                    parse_seek_table_payload(payload, info.seek_table);
                } else {
                    if (type != detail::kChunkValueTable || (info.flags & detail::kFlagHasValueTable) == 0u || saw_audio_frame || vtab != nullptr)
                        throw std::runtime_error("TAK-X: unknown container chunk type");
                    vtab = detail::ValueTable::parse(payload, info.format == SampleFormat::Int16 ? 2 : (info.format == SampleFormat::Int24 ? 3 : 0));
                }
                continue;
            }

            if ((info.flags & detail::kFlagHasValueTable) != 0u && vtab == nullptr) throw std::runtime_error("TAK-X: missing value table");
            saw_audio_frame = true;
            if (opts.recover_damaged) {
                bool const crc_ok = (detail::crc32_chunk(kChunkAudioFrame, plen, payload.data()) == stored_crc);
                uint64_t f_start = 0;
                uint32_t f_n = 0;
                bool hdr_ok = false;
                if (plen >= 12ULL) {
                    f_start = read_u64(payload.data());
                    f_n = read_u32(payload.data() + 8u);
                    hdr_ok = (f_n >= 1u && f_n <= kMaxFrameSamples && f_start == expected_next_sample);
                }
                if (!crc_ok) {
                    if (hdr_ok) {
                        emit_silence(f_start, f_n, "audio frame CRC-32 mismatch");
                        expected_next_sample += f_n;
                        if (!is_stdin && !recovery_seek_table.empty() && chunk_offset >= 0) {
                            auto next_it = std::lower_bound(
                                recovery_seek_table.begin(), recovery_seek_table.end(), expected_next_sample,
                                [](const SeekEntry &se, uint64_t target) { return se.start_sample < target; });
                            if (next_it != recovery_seek_table.end() && next_it->start_sample == expected_next_sample &&
                                next_it->file_offset > static_cast<uint64_t>(chunk_offset) &&
                                (recovery_file_size == 0ULL || next_it->file_offset < recovery_file_size)) {
                                std::streamoff const cur_off = takx_in.tellg();
                                if (cur_off < 0 || static_cast<uint64_t>(cur_off) != next_it->file_offset) {
                                    takx_in.clear();
                                    takx_in.seekg(static_cast<std::streamoff>(next_it->file_offset), std::ios::beg);
                                }
                            }
                        }
                        continue;
                    }
                    if (resync_via_seek_table(chunk_offset, "corrupt audio frame header/CRC")) continue;
                    res.stream_damaged = true;
                    break;
                }
                if (!hdr_ok) {
                    if (resync_via_seek_table(chunk_offset, "invalid audio frame header")) continue;
                    res.stream_damaged = true;
                    break;
                }
                expected_next_sample += f_n;

                auto decode_rec = [pay = std::move(payload), fmt = info.format, ch = info.channels, f_start,
                                   f_n]() -> DecodedFrameJobResult {
                    DecodedFrameJobResult dj;
                    dj.f_start = f_start;
                    dj.f_n = f_n;
                    auto fspan = std::span<const uint8_t>(pay).subspan(12u);
                    if (fmt == SampleFormat::Float32) {
                        std::vector<std::vector<uint32_t>> f32_bits;
                        detail::decode_float32_frame(fspan, ch, static_cast<int>(f_n), f32_bits);
                        pack_pcm_float32(f32_bits, ch, 0, static_cast<int>(f_n), dj.final_pcm);
                    } else if (fmt == SampleFormat::Float64) {
                        std::vector<std::vector<uint64_t>> f64_bits;
                        detail::decode_float64_frame(fspan, ch, static_cast<int>(f_n), f64_bits);
                        pack_pcm_float64(f64_bits, ch, 0, static_cast<int>(f_n), dj.final_pcm);
                    } else {
                        static thread_local std::vector<std::vector<int64_t>> tl_int_planar;
                        detail::decode_int_frame(fspan, ch, static_cast<int>(f_n), tl_int_planar);
                        pack_pcm_int(tl_int_planar, fmt, ch, 0, static_cast<int>(f_n), dj.final_pcm);
                    }
                    return dj;
                };
                try {
                    DecodedFrameJobResult dj = decode_rec();
                    consume_decoded(std::move(dj));
                } catch (const std::bad_alloc &) {
                    throw; // says nothing about the frame
                } catch (const std::exception &ex) {
                    emit_silence(f_start, f_n, std::string("frame decode error: ") + ex.what());
                }
                continue;
            }

            if (detail::crc32_chunk(kChunkAudioFrame, plen, payload.data()) != stored_crc) {
                throw std::runtime_error("TAK-X: audio frame CRC-32 mismatch");
            }
            if (plen < 12ULL) throw std::runtime_error("TAK-X: audio frame chunk too small");
            uint64_t const f_start = read_u64(payload.data());
            uint32_t const f_n = read_u32(payload.data() + 8u);
            if (f_n == 0 || f_n > kMaxFrameSamples) throw std::runtime_error("TAK-X: invalid frame sample count");
            if (f_start != expected_next_sample) {
                throw std::runtime_error("TAK-X: non-contiguous frame sample index");
            }
            expected_next_sample += f_n;

            std::vector<uint8_t> corr_payload;
            if (use_corr) {
                read_seq_corr_frame(f_start, f_n, corr_payload);
            }

            auto decode_job = [pay = std::move(payload), cpay = std::move(corr_payload), use_corr, fmt = info.format,
                               ch = info.channels, f_start, f_n, vtab]() -> DecodedFrameJobResult {
                DecodedFrameJobResult dj;
                dj.f_start = f_start;
                dj.f_n = f_n;
                auto fspan = std::span<const uint8_t>(pay).subspan(12u);

                if (fmt == SampleFormat::Float32) {
                    std::vector<std::vector<uint32_t>> f32_bits;
                    detail::decode_float32_frame(fspan, ch, static_cast<int>(f_n), f32_bits);
                    if (use_corr) {
                        pack_pcm_float32(f32_bits, ch, 0, static_cast<int>(f_n), dj.lossy_pcm);
                        apply_correction_float32(std::span<const uint8_t>(cpay).subspan(12u), ch, static_cast<int>(f_n),
                                                 f32_bits);
                    }
                    pack_pcm_float32(f32_bits, ch, 0, static_cast<int>(f_n), dj.final_pcm);
                } else if (fmt == SampleFormat::Float64) {
                    std::vector<std::vector<uint64_t>> f64_bits;
                    detail::decode_float64_frame(fspan, ch, static_cast<int>(f_n), f64_bits);
                    if (use_corr) {
                        pack_pcm_float64(f64_bits, ch, 0, static_cast<int>(f_n), dj.lossy_pcm);
                        apply_correction_float64(std::span<const uint8_t>(cpay).subspan(12u), ch, static_cast<int>(f_n),
                                                 f64_bits);
                    }
                    pack_pcm_float64(f64_bits, ch, 0, static_cast<int>(f_n), dj.final_pcm);
                } else {
                    static thread_local std::vector<std::vector<int64_t>> tl_int_planar;
                    detail::decode_int_frame(fspan, ch, static_cast<int>(f_n), tl_int_planar);
                    if (use_corr) {
                        pack_pcm_int(tl_int_planar, fmt, ch, 0, static_cast<int>(f_n), dj.lossy_pcm);
                        apply_correction_int(std::span<const uint8_t>(cpay).subspan(12u), ch, static_cast<int>(f_n),
                                             tl_int_planar);
                    }
                    pack_pcm_int(tl_int_planar, fmt, ch, 0, static_cast<int>(f_n), dj.final_pcm);
                    if (vtab != nullptr) vtab->restore(dj.final_pcm);
                }
                return dj;
            };

            if (pool != nullptr) {
                in_flight.push_back(pool->submit(std::move(decode_job)));
                while (in_flight.size() >= max_in_flight) drain_decoded();
            } else {
                std::promise<DecodedFrameJobResult> prom;
                try {
                    prom.set_value(decode_job());
                } catch (...) {
                    prom.set_exception(std::current_exception());
                }
                in_flight.push_back(prom.get_future());
                drain_decoded();
            }
        }

        while (!in_flight.empty()) drain_decoded();

        if (opts.recover_damaged) {
            if (!saw_footer) {
                res.stream_damaged = true;
            } else if (res.decoded_samples != info.total_samples || res.decoded_frames != info.total_frames) {
                res.stream_damaged = true;
            }
            if (res.decoded_frames == 0 && res.stream_damaged && !saw_footer) {
                throw std::runtime_error("TAK-X: no audio frames could be recovered");
            }
            if (res.damaged_frames == 0 && !res.stream_damaged && opts.verify_md5 && info.has_md5) {
                main_md5_ctx.finalize();
                auto const main_md5 = main_md5_ctx.digest();
                if (main_md5 == info.md5) {
                    res.computed_md5 = main_md5;
                    res.md5_verified = true;
                } else {
                    res.stream_damaged = true;
                }
            }
        } else {
            if (!saw_footer) {
                throw std::runtime_error("TAK-X: stream truncated before footer");
            }
            if (res.decoded_samples != info.total_samples) {
                throw std::runtime_error("TAK-X: decoded sample count does not match footer");
            }
            if (res.decoded_frames != info.total_frames) {
                throw std::runtime_error("TAK-X: decoded frame count does not match footer");
            }

            if (use_corr) {
                // Consume any trailing SeekTable in .takxc and validate its CXKT footer.
                bool saw_cfooter = false;
                while (true) {
                    int const ct = corr_in->get();
                    if (ct == EOF) break;
                    uint8_t const ctype = static_cast<uint8_t>(ct);
                    if (ctype == kChunkFooter) {
                        std::array<uint8_t, kCorrFooterSize> cf{};
                        cf[0] = kChunkFooter;
                        if (!read_exact(*corr_in, cf.data() + 1u, kCorrFooterSize - 1u)) {
                            throw std::runtime_error("TAK-X: truncated .takxc footer");
                        }
                        parse_corr_footer(cf, corr_info);
                        saw_cfooter = true;
                        break;
                    }
                    uint8_t clen_b[8]{};
                    if (!read_exact(*corr_in, clen_b, 8u))
                        throw std::runtime_error("TAK-X: truncated .takxc trailing chunk");
                    uint64_t const cplen = read_u64(clen_b);
                    uint64_t const max_allowed = (ctype == kChunkWaveMeta) ? kMaxMetaChunkBytes : kMaxFrameChunkBytes;
                    if (cplen > max_allowed) throw std::runtime_error("TAK-X: oversized .takxc trailing chunk");
                    if (ctype != kChunkWaveMeta && ctype != kChunkSeekTable && ctype != kChunkTags) {
                        throw std::runtime_error("TAK-X: unknown .takxc trailing chunk type");
                    }
                    std::vector<uint8_t> body;
                    uint8_t ccrc_b[4]{};
                    if (!read_chunk_payload(*corr_in, cplen, body) || !read_exact(*corr_in, ccrc_b, 4u)) {
                        throw std::runtime_error("TAK-X: truncated .takxc trailing chunk body");
                    }
                    if (detail::crc32_chunk(ctype, cplen, body.data()) != read_u32(ccrc_b)) {
                        throw std::runtime_error("TAK-X: .takxc trailing chunk CRC-32 mismatch");
                    }
                    validate_corr_meta_payload(ctype, body);
                }
                if (!saw_cfooter) throw std::runtime_error("TAK-X: .takxc missing CXKT footer");
                if (corr_info.total_samples != res.decoded_samples || corr_info.total_frames != res.decoded_frames) {
                    throw std::runtime_error("TAK-X: .takxc sample/frame count mismatch");
                }
            }

            if (use_corr) {
                main_md5_ctx.finalize();
                auto const main_md5 = main_md5_ctx.digest();
                if (info.has_md5 && main_md5 != info.md5) {
                    throw std::runtime_error("TAK-X: MD5 verification FAILED (decoded PCM differs from footer MD5)");
                }
                if (main_md5 != corr_info.lossy_md5) {
                    throw std::runtime_error("TAK-X: .takxc lossy MD5 mismatch (wrong correction file paired)");
                }
                restored_md5_ctx.finalize();
                res.computed_md5 = restored_md5_ctx.digest();
                if (res.computed_md5 != corr_info.orig_md5) {
                    throw std::runtime_error("TAK-X: hybrid lossless MD5 verification FAILED");
                }
                res.md5_verified = true;
            } else if (opts.verify_md5 && info.has_md5) {
                main_md5_ctx.finalize();
                auto const main_md5 = main_md5_ctx.digest();
                if (main_md5 != info.md5) {
                    throw std::runtime_error("TAK-X: MD5 verification FAILED (decoded PCM differs from footer MD5)");
                }
                res.computed_md5 = main_md5;
                res.md5_verified = true;
            }
        }

        if (!opts.verify_only && wav_out != nullptr) {
            ensure_output_header();
            if (!meta_tail.empty()) {
                wav_out->write(reinterpret_cast<const char *>(meta_tail.data()),
                               static_cast<std::streamsize>(meta_tail.size()));
                if (!(*wav_out)) throw std::runtime_error("TAK-X: failed to write restored WAV tail");
            } else if (synthesized_header && !is_stdout) {
                if (!(*wav_out)) throw std::runtime_error("TAK-X: output stream write error");
                uint64_t const hdr_samples = opts.has_range ? written_range_samples : res.decoded_samples;
                if (hdr_samples != synthesized_header_samples) {
                    wav_out->seekp(0, std::ios::beg);
                    if (*wav_out) {
                        auto fixed = build_wav_header(info, hdr_samples, synthesized_header_is_rf64);
                        if (fixed.size() != synthesized_header_size) {
                            throw std::runtime_error(
                                "TAK-X: synthesized WAV exceeded 4 GiB RIFF limit without RF64 header");
                        }
                        wav_out->write(reinterpret_cast<const char *>(fixed.data()),
                                       static_cast<std::streamsize>(fixed.size()));
                        if (!(*wav_out)) throw std::runtime_error("TAK-X: failed to patch WAV header");
                        wav_out->seekp(0, std::ios::end);
                    } else {
                        wav_out->clear();
                    }
                }
            }
            wav_out->flush();
            if (!(*wav_out)) throw std::runtime_error("TAK-X: output flush error");
        }

        if (saw_footer && !is_stdin) {
            std::streamoff const footer_end = takx_in.tellg();
            if (footer_end >= 0 && takx_in.seekg(0, std::ios::end)) {
                info.trailing_bytes = static_cast<uint64_t>(static_cast<std::streamoff>(takx_in.tellg()) - footer_end);
                takx_in.seekg(footer_end, std::ios::beg);
            }
        }

        res.info = std::move(info);
        return res;
    }

} // namespace takx
