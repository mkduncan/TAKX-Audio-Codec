// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/cli/takc.cpp
#include "takc_cli.hpp"

using namespace takdecomp;

namespace takc_cli {

    namespace {

        // Little-endian metadata/WAV helpers (host-endian independent).
        static uint32_t le24(const uint8_t *p) {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16);
        }

        static void write_le16(std::ostream &os, uint16_t v) {
            uint8_t const b[2] = {static_cast<uint8_t>(v & 0xFFu), static_cast<uint8_t>((v >> 8) & 0xFFu)};
            os.write(reinterpret_cast<const char *>(b), 2);
        }

        static void write_le32(std::ostream &os, uint32_t v) {
            uint8_t const b[4] = {static_cast<uint8_t>(v & 0xFFu), static_cast<uint8_t>((v >> 8) & 0xFFu),
                                  static_cast<uint8_t>((v >> 16) & 0xFFu), static_cast<uint8_t>((v >> 24) & 0xFFu)};
            os.write(reinterpret_cast<const char *>(b), 4);
        }

        static void write_le64(std::ostream &os, uint64_t v) {
            write_le32(os, static_cast<uint32_t>(v & 0xFFFFFFFFull));
            write_le32(os, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFull));
        }

        // Exact modular two's-complement reconstruction matching tak_encoder.cpp wrap_bps_diff.
        static inline int32_t wrap_bps_add(int32_t lossy, int32_t err, int bps) {
            uint32_t const sum = static_cast<uint32_t>(lossy) + static_cast<uint32_t>(err);
            if (bps == 8) return static_cast<int8_t>(sum & 0xFFu);
            if (bps == 16) return static_cast<int16_t>(sum & 0xFFFFu);
            uint32_t u24 = sum & 0xFFFFFFu;
            if ((u24 & 0x800000u) != 0u) u24 |= 0xFF000000u;
            return static_cast<int32_t>(u24);
        }

        struct TakcHeader {
            uint8_t version = 0;
            uint8_t flags = 0;
            uint8_t bps = 0;
            uint8_t channels = 0;
            std::array<uint8_t, 16> orig_md5{};
            std::array<uint8_t, 16> lossy_md5{};
        };

        static constexpr size_t kTakcHeaderSize = 43;

        static bool parse_takc_header(const uint8_t *data, size_t size, TakcHeader &out, std::string &err) {
            if (size < kTakcHeaderSize + 4) {
                err = "correction file too small";
                return false;
            }
            if (std::memcmp(data, "TAKC", 4) != 0) {
                err = "not a TAKC correction file";
                return false;
            }
            uint32_t const calc_crc = compute_crc24(data, 40);
            uint32_t const stored_crc = (static_cast<uint32_t>(data[40]) << 16) |
                                        (static_cast<uint32_t>(data[41]) << 8) | static_cast<uint32_t>(data[42]);
            if (calc_crc != stored_crc) {
                err = "TAKC header CRC-24 mismatch";
                return false;
            }
            out.version = data[4];
            out.flags = data[5];
            out.bps = data[6];
            out.channels = data[7];
            if (out.version != 1) {
                err = "unsupported TAKC version";
                return false;
            }
            if (out.bps != 8 && out.bps != 16 && out.bps != 24) {
                err = "invalid TAKC bit depth";
                return false;
            }
            if (out.channels < 1 || out.channels > constants::MAX_CHANNELS) {
                err = "invalid TAKC channel count";
                return false;
            }
            std::memcpy(out.orig_md5.data(), data + 8, 16);
            std::memcpy(out.lossy_md5.data(), data + 24, 16);
            return true;
        }

        // Everything taken from the metadata area in front of the audio frames.
        struct Metadata {
            StreamInfo stream_info{};
            bool has_stream_info = false;
            uint64_t audio_size = 0; // from the last-frame block, when present
            bool has_audio_size = false;
            std::vector<uint8_t> wave_head; // original wave file bytes before the PCM
            std::vector<uint8_t> wave_tail; // ... and after it (foreign chunks, pad byte)
            bool has_wave_data = false;
            std::array<uint8_t, 16> md5{}; // digest of the raw audio, when stored
            bool has_md5 = false;
            std::array<uint8_t, 4> encoder_info{}; // version and preset, as the reference stores it
            bool has_encoder_info = false;
            bool has_seek_table = false;
            SeekIndex seek_index;
            size_t audio_start = 0;
        };

        // Where the audio ends when the metadata does not say it: finds the last frame as --seek finds a frame, and
        // decodes only from there. Returns `file_end` when there is no intact last frame.
        uint64_t find_audio_end(std::istream &is, uint64_t audio_start, uint64_t file_end, StreamInfo info) {
            SeekIndex::SeekTarget last{};
            BufferedTakReader reader(is);
            if (info.samples <= 0 ||
                !SeekIndex{}.resolve_sample(is, audio_start, file_end - audio_start, info,
                                            static_cast<uint64_t>(info.samples) - 1u, last) ||
                !reader.seek_and_reset(last.abs_offset, file_end - last.abs_offset)) {
                return file_end;
            }
            Decoder decoder;
            try {
                do {
                    reader.ensure();
                    size_t const consumed = decoder.decode_frame_in_place(reader.available(), info);
                    if (consumed == 0 || consumed > reader.available().size()) return file_end;
                    reader.consume(consumed);
                } while ((info.flags & constants::FRAME_FLAG_IS_LAST) == 0);
            } catch (const std::exception &) {
                return file_end;
            }
            return last.abs_offset + reader.total_consumed();
        }

        // The metadata blocks we read end with a 3-byte big-endian CRC-24 over the
        // rest of the block payload.
        static bool has_valid_block_crc(const uint8_t *payload, size_t payload_size) {
            if (payload_size < 3) {
                return false;
            }
            size_t const len = payload_size - 3;
            uint32_t const crc = compute_crc24(payload, len);
            uint32_t const stored = (static_cast<uint32_t>(payload[len]) << 16) |
                                    (static_cast<uint32_t>(payload[len + 1]) << 8) |
                                    static_cast<uint32_t>(payload[len + 2]);
            return crc == stored;
        }

        static bool process_metadata_block(MetaDataType type, const uint8_t *p, uint32_t size, Metadata &md,
                                           std::string &err) {
            // The blocks that shape the decoded output are CRC-protected: their
            // contents are trusted below, so a mismatch must stop the decode.
            if (type == MetaDataType::StreamInfo || type == MetaDataType::SimpleWaveData ||
                type == MetaDataType::LastFrame || type == MetaDataType::Md5 || type == MetaDataType::Encoder) {
                if (!has_valid_block_crc(p, size)) {
                    err = "metadata block CRC mismatch";
                    return false;
                }
            }

            if (size < 3) {
                return true;
            }
            const size_t payload = size - 3; // excludes the block CRC

            if (type == MetaDataType::StreamInfo) {
                if (payload < 10) {
                    err = "invalid stream info block size";
                    return false;
                }
                BitStreamReader gb(std::span<const uint8_t>(p, payload));
                try {
                    md.stream_info = Decoder::parse_streaminfo(gb);
                    md.has_stream_info = true;
                } catch (const std::exception &) {
                    err = "invalid stream info block";
                    return false;
                }
            } else if (type == MetaDataType::LastFrame) {
                if (payload < 8) {
                    err = "invalid last frame block size";
                    return false;
                }
                BitStreamReader gb(std::span<const uint8_t>(p, payload));
                md.audio_size = gb.get_bits64(40) + gb.get_bits(24);
                md.has_audio_size = md.audio_size > 0;
            } else if (type == MetaDataType::Md5) {
                if (payload != 16) {
                    err = "invalid MD5 block size";
                    return false;
                }
                std::memcpy(md.md5.data(), p, 16);
                md.has_md5 = true;
            } else if (type == MetaDataType::Encoder) {
                if (payload < 4) {
                    err = "invalid encoder info block size";
                    return false;
                }
                // [patch][minor][major][eval<<4 | preset] - the reference's version layout.
                std::memcpy(md.encoder_info.data(), p, 4);
                md.has_encoder_info = true;
            } else if (type == MetaDataType::SeekTable) {
                md.has_seek_table = true;
                md.seek_index.parse_tkst(p, size);
            } else if (type == MetaDataType::SimpleWaveData) {
                if (payload < 6) {
                    err = "invalid wave data block size";
                    return false;
                }
                // [head:24][tail:24][head bytes][tail bytes]
                const uint32_t head = le24(p);
                const uint32_t tail = le24(p + 3);
                // A header shorter than a minimal RIFF/WAVE header cannot be restored.
                if (head >= 44 && 6ull + head + tail <= payload) {
                    md.wave_head.assign(p + 6, p + 6 + head);
                    md.wave_tail.assign(p + 6 + head, p + 6 + head + tail);
                    md.has_wave_data = true;
                } else {
                    err = "invalid wave data block layout";
                    return false;
                }
            }
            return true;
        }

        // Streams ONLY the metadata blocks from any open stream (seekable file, embedded
        // TAKC stream, or non-seekable stdin pipe) in O(header) memory. Leaves `is`
        // positioned at byte 0 of the first audio frame.
        static bool parse_metadata_stream(std::istream &is, uint64_t stream_size, Metadata &md, std::string &err,
                                          bool is_seekable = true) {
            if (is_seekable && stream_size < 8) {
                err = "file too small";
                return false;
            }
            char magic[4]{};
            is.read(magic, 4);
            if (!is || is.gcount() != 4 || std::memcmp(magic, "tBaK", 4) != 0) {
                err = "not a TAK file";
                return false;
            }

            uint64_t pos = 4;
            std::vector<uint8_t> body_buf;
            std::array<uint8_t, 16384> skip_buf{};
            for (;;) {
                if (is_seekable && pos + 4 > stream_size) {
                    err = "truncated metadata (no end marker)";
                    return false;
                }
                uint8_t hdr[4]{};
                is.read(reinterpret_cast<char *>(hdr), 4);
                if (!is || is.gcount() != 4) {
                    err = "truncated metadata (no end marker)";
                    return false;
                }

                const auto type = static_cast<MetaDataType>(hdr[0] & 0x7fu);
                const uint32_t size = le24(hdr + 1);
                const uint64_t body = pos + 4;
                if (is_seekable && static_cast<uint64_t>(size) > stream_size - body) {
                    err = "truncated metadata block";
                    return false;
                }

                if (type == MetaDataType::End) {
                    if (size > 0) {
                        if (is_seekable) {
                            is.seekg(static_cast<std::streamoff>(size), std::ios::cur);
                            if (!is) {
                                err = "truncated metadata end block";
                                return false;
                            }
                        } else {
                            uint32_t rem = size;
                            while (rem > 0) {
                                size_t const take = std::min<size_t>(skip_buf.size(), rem);
                                is.read(reinterpret_cast<char *>(skip_buf.data()), static_cast<std::streamsize>(take));
                                if (!is || static_cast<size_t>(is.gcount()) != take) {
                                    err = "truncated metadata end block";
                                    return false;
                                }
                                rem -= static_cast<uint32_t>(take);
                            }
                        }
                    }
                    md.audio_start = static_cast<size_t>(body + size);
                    return true;
                }

                bool const need_body = (type == MetaDataType::StreamInfo || type == MetaDataType::SimpleWaveData ||
                                        type == MetaDataType::LastFrame || type == MetaDataType::Md5 ||
                                        type == MetaDataType::Encoder || type == MetaDataType::SeekTable);
                if (need_body) {
                    // Bound non-seekable metadata allocation to TAK's 24-bit limit (16 MiB).
                    body_buf.resize(size);
                    if (size > 0) {
                        is.read(reinterpret_cast<char *>(body_buf.data()), static_cast<std::streamsize>(size));
                        if (!is || static_cast<uint32_t>(is.gcount()) != size) {
                            err = "truncated metadata block";
                            return false;
                        }
                    }
                    if (!process_metadata_block(type, body_buf.data(), size, md, err)) {
                        return false;
                    }
                } else if (is_seekable) {
                    is.seekg(static_cast<std::streamoff>(size), std::ios::cur);
                    if (!is) {
                        err = "truncated metadata block";
                        return false;
                    }
                } else {
                    uint32_t rem = size;
                    while (rem > 0) {
                        size_t const take = std::min<size_t>(skip_buf.size(), rem);
                        is.read(reinterpret_cast<char *>(skip_buf.data()), static_cast<std::streamsize>(take));
                        if (!is || static_cast<size_t>(is.gcount()) != take) {
                            err = "truncated metadata block";
                            return false;
                        }
                        rem -= static_cast<uint32_t>(take);
                    }
                }

                pos = body + size;
            }
        }

        // Writes a WAV header (standard RIFF, or EBU RF64 automatically when >4 GiB)
        // for streams that carry no original wave data.
        static bool write_wav_header(std::ostream &os, const int sample_rate, const int channels, const int bps,
                                     uint32_t channel_mask, const uint64_t data_size) {
            const bool extensible = channels > 2;

            if (extensible && channel_mask == 0) {
                channel_mask = (1u << channels) - 1u;
            }

            const uint64_t pad = data_size & 1u;
            const uint32_t fmt_size = extensible ? 40u : 16u;
            const uint64_t riff_size64 = 4ull + (8ull + fmt_size) + 8ull + data_size + pad;
            const bool use_rf64 = (riff_size64 > 0xFFFFFFFFull || data_size > 0xFFFFFFFFull);

            if (use_rf64) {
                const uint64_t rf64_riff_size = 4ull + (8ull + 28ull) + (8ull + fmt_size) + 8ull + data_size + pad;
                const uint64_t block_align = static_cast<uint64_t>(channels) * static_cast<uint64_t>(bps / 8);
                const uint64_t sample_count = (block_align > 0) ? (data_size / block_align) : 0ull;
                os.write("RF64", 4);
                write_le32(os, 0xFFFFFFFFu);
                os.write("WAVE", 4);
                os.write("ds64", 4);
                write_le32(os, 28u);
                write_le64(os, rf64_riff_size);
                write_le64(os, data_size);
                write_le64(os, sample_count);
                write_le32(os, 0u);
            } else {
                os.write("RIFF", 4);
                write_le32(os, static_cast<uint32_t>(riff_size64));
                os.write("WAVE", 4);
            }

            os.write("fmt ", 4);
            write_le32(os, fmt_size);

            write_le16(os, 1u); // PCM
            write_le16(os, static_cast<uint16_t>(channels));
            write_le32(os, static_cast<uint32_t>(sample_rate));
            const uint32_t byte_rate =
                static_cast<uint32_t>(sample_rate) * static_cast<uint32_t>(channels) * static_cast<uint32_t>(bps / 8);
            write_le32(os, byte_rate);
            write_le16(os, static_cast<uint16_t>(channels * (bps / 8)));
            write_le16(os, static_cast<uint16_t>(bps));

            if (extensible) {
                write_le16(os, 22u);
                write_le16(os, static_cast<uint16_t>(bps));
                write_le32(os, channel_mask);
                const uint8_t subformat[16] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                               0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
                os.write(reinterpret_cast<const char *>(subformat), 16);
            }

            os.write("data", 4);
            write_le32(os, use_rf64 ? 0xFFFFFFFFu : static_cast<uint32_t>(data_size));
            return os.good();
        }

    } // namespace

    // Reports what a stream contains without reading or decoding the audio frames:
    // only the metadata blocks at the front of the file (or stdin) are read and CRC-checked.
    int do_file_info(const std::string &input_file, bool no_correction, const std::string &explicit_corr_file) {
        uint64_t file_size = 0;
        bool has_file_size = false;
        Metadata md;
        std::string err;

        if (input_file == "-") {
            set_binary_mode(stdin);
            if (!parse_metadata_stream(std::cin, std::numeric_limits<uint64_t>::max(), md, err, false)) {
                if (err == "not a TAK file") {
                    std::cerr << "Not a valid TAK file.\n";
                } else {
                    std::cerr << "Invalid TAK file: " << err << ".\n";
                }
                return 1;
            }
        } else {
            std::ifstream is(input_file, std::ios::binary);
            if (!is) {
                std::cerr << "Failed to open input file.\n";
                return 1;
            }

            is.seekg(0, std::ios::end);
            std::streampos const end_pos = is.tellg();
            if (end_pos < 8) {
                std::cerr << "Not a valid TAK file.\n";
                return 1;
            }
            file_size = static_cast<uint64_t>(end_pos);
            has_file_size = true;
            is.seekg(0, std::ios::beg);

            if (!parse_metadata_stream(is, file_size, md, err, true)) {
                if (err == "not a TAK file") {
                    std::cerr << "Not a valid TAK file.\n";
                } else {
                    std::cerr << "Invalid TAK file: " << err << ".\n";
                }
                return 1;
            }
        }
        if (!md.has_stream_info) {
            std::cerr << "No stream info found.\n";
            return 1;
        }

        StreamInfo const &si = md.stream_info;
        uint64_t const available = has_file_size ? (file_size - md.audio_start) : 0;
        uint64_t const audio_bytes =
            (md.has_audio_size && (!has_file_size || md.audio_size <= available)) ? md.audio_size : available;
        double const pcm_bytes = static_cast<double>(si.samples) * si.channels * (static_cast<double>(si.bps) / 8.0);
        double const compression =
            (pcm_bytes > 0 && audio_bytes > 0) ? 100.0 * static_cast<double>(audio_bytes) / pcm_bytes : 0.0;
        int64_t const frames = si.frame_samples > 0 ? (si.samples + si.frame_samples - 1) / si.frame_samples : 0;
        double const seconds = si.sample_rate > 0 ? static_cast<double>(si.samples) / si.sample_rate : 0.0;
        int const frame_ms =
            si.sample_rate > 0 ? static_cast<int>(static_cast<int64_t>(si.frame_samples) * 1000 / si.sample_rate) : 0;

        auto line = [](const char *label) { std::cout << "  " << std::left << std::setw(26) << label << std::right; };

        std::cout << "=== " << input_file << " ===========\n\n";
        std::cout << std::fixed << std::setprecision(2);
        line("File size:");
        if (has_file_size) {
            std::cout << static_cast<double>(file_size) / (1024.0 * 1024.0) << " MB (" << file_size << " bytes)\n";
        } else {
            std::cout << "Stream (stdin)\n";
        }
        line("Header size:");
        std::cout << md.audio_start << " bytes\n";
        line("Audio data:");
        if (audio_bytes > 0)
            std::cout << audio_bytes << " bytes\n";
        else
            std::cout << "Unknown (streaming)\n";
        line("Compression:");
        if (audio_bytes > 0)
            std::cout << compression << " % of raw PCM\n";
        else
            std::cout << "Unknown (streaming)\n";
        line("Samples per channel:");
        std::cout << si.samples << "\n";
        line("Frames:");
        std::cout << frames << " (" << si.frame_samples << " samples per frame)\n";
        line("File duration:");
        std::cout << seconds << " sec\n";
        line("Frame duration:");
        std::cout << frame_ms << " ms\n";
        line("Seek table:");
        if (md.seek_index.has_entries()) {
            std::cout << "Available (TKST, " << md.seek_index.size() << " entries, interval "
                      << md.seek_index.interval_frames() << " frames)\n";
        } else {
            std::cout << (md.has_seek_table ? "Available" : "Not available") << "\n";
        }
        line("Audio format:");
        std::cout << "PCM, " << si.sample_rate << " Hz, " << si.bps << " Bits, " << si.channels << " Channels";
        if (si.channels > 2 && si.ch_layout != 0) {
            std::cout << " (layout 0x" << std::hex << si.ch_layout << std::dec << ")";
        }
        std::cout << "\n";

        line("Encoder:");
        if (md.has_encoder_info) {
            int const base_p = md.encoder_info[3] & 0x0F;
            int const eval_l = (md.encoder_info[3] >> 4) & 0x0F;
            std::cout << "V " << int(md.encoder_info[2]) << '.' << int(md.encoder_info[1]) << '.'
                      << int(md.encoder_info[0]) << ", -p" << base_p;
            if (eval_l == 1)
                std::cout << 'e';
            else if (eval_l == 2)
                std::cout << 'm';
            std::cout << "\n";
        } else {
            std::cout << "Not available\n";
        }
        line("Stored MD5:");
        std::cout << (md.has_md5 ? hex16(md.md5) : std::string("Not available")) << "\n";
        line("Wave file meta data:");
        std::cout << "Header " << md.wave_head.size() << ", Footer " << md.wave_tail.size() << " Bytes\n";

        if (!no_correction) {
            std::string corr_path = explicit_corr_file;
            if (corr_path.empty() && input_file != "-") {
                std::string const cand = input_file + "c";
                std::error_code ec;
                if (std::filesystem::exists(cand, ec)) corr_path = cand;
            }
            if (!corr_path.empty()) {
                std::ifstream cis(corr_path, std::ios::binary);
                if (cis) {
                    cis.seekg(0, std::ios::end);
                    std::streampos const cend = cis.tellg();
                    if (cend >= static_cast<std::streampos>(kTakcHeaderSize + 4)) {
                        uint8_t hdr[kTakcHeaderSize + 4]{};
                        cis.seekg(0, std::ios::beg);
                        cis.read(reinterpret_cast<char *>(hdr), static_cast<std::streamsize>(sizeof(hdr)));
                        TakcHeader th;
                        std::string cerr;
                        if (cis && parse_takc_header(hdr, sizeof(hdr), th, cerr) &&
                            std::memcmp(hdr + kTakcHeaderSize, "tBaK", 4) == 0) {
                            uint64_t const corr_size = static_cast<uint64_t>(cend);
                            double const combined_pct =
                                pcm_bytes > 0 ? 100.0 * static_cast<double>(file_size + corr_size) / pcm_bytes : 0.0;
                            line("Hybrid correction:");
                            std::cout << corr_path << " (" << corr_size << " bytes; combined " << combined_pct
                                      << " % of raw PCM)\n";
                            if ((th.flags & 0x01u) != 0u) {
                                line("Original lossless MD5:");
                                std::cout << hex16(th.orig_md5) << "\n";
                            }
                        }
                    }
                }
            }
        }
        if (input_file != "-") {
            auto const tags = extract_tak_ape_tags(input_file);
            if (!tags.empty()) {
                line("APEv2 tags:");
                std::cout << tags.size() << " item(s)\n";
                for (const auto &[k, v] : tags) {
                    std::cout << "  " << k << " = " << v << "\n";
                }
            }
        }
        return 0;
    }

    static void pack_channels_to_pcm(const std::vector<std::vector<int32_t>> &decoded_channels, int nb_samples,
                                     int channels, int bps, std::vector<uint8_t> &pcm_buf, int start_sample = 0) {
        size_t const bytes_per_sample = static_cast<size_t>(bps / 8);
        size_t const frame_pcm_bytes =
            static_cast<size_t>(nb_samples) * static_cast<size_t>(channels) * bytes_per_sample;
        pcm_buf.resize(frame_pcm_bytes);

        uint8_t *dst = pcm_buf.data();
        int const end_s = start_sample + nb_samples;
        if (bps == 16 && channels == 2) {
            const int32_t *c0 = decoded_channels[0].data() + start_sample;
            const int32_t *c1 = decoded_channels[1].data() + start_sample;
            simd::pack_stereo_i16_fast(c0, c1, nb_samples, dst);
        } else if (bps == 16 && channels == 1) {
            const int32_t *c0 = decoded_channels[0].data() + start_sample;
            simd::pack_mono_i16_fast(c0, nb_samples, dst);
        } else if (bps == 24 && channels == 2) {
            const int32_t *c0 = decoded_channels[0].data() + start_sample;
            const int32_t *c1 = decoded_channels[1].data() + start_sample;
            for (int s = 0; s < nb_samples; ++s) {
                uint32_t const v0 = static_cast<uint32_t>(c0[s]);
                uint32_t const v1 = static_cast<uint32_t>(c1[s]);
                dst[0] = static_cast<uint8_t>(v0 & 0xFFu);
                dst[1] = static_cast<uint8_t>((v0 >> 8) & 0xFFu);
                dst[2] = static_cast<uint8_t>((v0 >> 16) & 0xFFu);
                dst[3] = static_cast<uint8_t>(v1 & 0xFFu);
                dst[4] = static_cast<uint8_t>((v1 >> 8) & 0xFFu);
                dst[5] = static_cast<uint8_t>((v1 >> 16) & 0xFFu);
                dst += 6;
            }
        } else if (bps == 8) {
            for (int s = start_sample; s < end_s; ++s) {
                for (int c = 0; c < channels; ++c) {
                    *dst++ =
                        static_cast<uint8_t>(decoded_channels[static_cast<size_t>(c)][static_cast<size_t>(s)] + 0x80);
                }
            }
        } else if (bps == 16) {
            for (int s = start_sample; s < end_s; ++s) {
                for (int c = 0; c < channels; ++c) {
                    uint32_t const v =
                        static_cast<uint32_t>(decoded_channels[static_cast<size_t>(c)][static_cast<size_t>(s)]);
                    *dst++ = static_cast<uint8_t>(v & 0xFFu);
                    *dst++ = static_cast<uint8_t>((v >> 8) & 0xFFu);
                }
            }
        } else if (bps == 24) {
            for (int s = start_sample; s < end_s; ++s) {
                for (int c = 0; c < channels; ++c) {
                    uint32_t const v =
                        static_cast<uint32_t>(decoded_channels[static_cast<size_t>(c)][static_cast<size_t>(s)]);
                    *dst++ = static_cast<uint8_t>(v & 0xFFu);
                    *dst++ = static_cast<uint8_t>((v >> 8) & 0xFFu);
                    *dst++ = static_cast<uint8_t>((v >> 16) & 0xFFu);
                }
            }
        }
    }

    // the decoded audio MD5 with the stored digest.  When a matching .takc hybrid
    // correction file is present (unless -noc is specified), both streams are decoded
    // in lockstep in O(frame) memory to restore bit-exact lossless PCM.
    int do_decode(const std::string &input_file, const std::string &output_file, bool test_only, bool check_md5,
                  bool quiet, bool no_correction, const std::string &explicit_corr_file, bool require_correction,
                  const std::string &seek_spec, int threads, std::string *warning, const std::atomic<bool> *cancel,
                  StreamHashCapture *hashes) {
        bool const from_stdin = (input_file == "-");
        bool const to_stdout = (!test_only && output_file == "-");
        bool const has_seek = !seek_spec.empty();
        if (has_seek && from_stdin) {
            std::cerr << "Error: --seek requires a seekable file input (cannot seek stdin '-').\n";
            return 1;
        }
        if (has_seek && check_md5) {
            std::cerr << "Error: -md5 full-stream verification cannot be combined with partial --seek.\n";
            return 1;
        }
        if (to_stdout) {
            set_binary_mode(stdout);
            quiet = true;
        }

        bool const use_hash_in = (!from_stdin && !has_seek && hashes != nullptr && hashes->want_source);
        bool const use_hash_out = (!test_only && !to_stdout && hashes != nullptr && hashes->want_output);
        std::optional<SharedDualMd5> dual_md5;
        SharedDualMd5 *dual_ptr = nullptr;
        if (use_hash_in && use_hash_out) {
            dual_md5.emplace();
            dual_ptr = &(*dual_md5);
        }
        std::optional<HashingInputStreambuf> hash_in_buf;
        std::unique_ptr<std::istream> hash_in_stream;
        std::ifstream in_file;
        std::istream *in_stream = nullptr;
        uint64_t file_size = std::numeric_limits<uint64_t>::max();
        if (from_stdin) {
            set_binary_mode(stdin);
            in_stream = &std::cin;
        } else if (use_hash_in) {
            std::filesystem::path const in_path = path_from_utf8(input_file);
            hash_in_buf.emplace(hashes->expected_source_size, hashes->want_sample, cancel, dual_ptr);
            if (!hash_in_buf->open(in_path)) {
                std::cerr << "Failed to open input file.\n";
                return 1;
            }
            std::error_code sz_ec;
            uintmax_t const raw_sz = std::filesystem::file_size(in_path, sz_ec);
            if (sz_ec || raw_sz < 8u) {
                std::cerr << "Not a valid TAK file.\n";
                return 1;
            }
            file_size = static_cast<uint64_t>(raw_sz);
            hash_in_stream = std::make_unique<std::istream>(&(*hash_in_buf));
            in_stream = hash_in_stream.get();
        } else {
            in_file.open(input_file, std::ios::binary);
            if (!in_file) {
                std::cerr << "Failed to open input file.\n";
                return 1;
            }
            in_file.seekg(0, std::ios::end);
            std::streampos const end_pos = in_file.tellg();
            if (end_pos < 8) {
                std::cerr << "Not a valid TAK file.\n";
                return 1;
            }
            file_size = static_cast<uint64_t>(end_pos);
            in_file.seekg(0, std::ios::beg);
            in_stream = &in_file;
        }

        Metadata md;
        std::string err;
        if (!parse_metadata_stream(*in_stream, file_size, md, err, !from_stdin)) {
            if (err == "not a TAK file" || err == "file too small") {
                std::cerr << "Not a valid TAK file.\n";
            } else {
                std::cerr << "Invalid TAK file: " << err << ".\n";
            }
            return 1;
        }
        if (!md.has_stream_info) {
            std::cerr << "No stream info found.\n";
            return 1;
        }
        if (!from_stdin && md.audio_start >= file_size) {
            std::cerr << "No audio data found.\n";
            return 1;
        }

        uint64_t const available_bytes =
            from_stdin ? std::numeric_limits<uint64_t>::max() : (file_size - md.audio_start);
        uint64_t const audio_len =
            (md.has_audio_size && (from_stdin || md.audio_size <= available_bytes)) ? md.audio_size : available_bytes;

        StreamInfo stream_info = md.stream_info;
        int const orig_sr = stream_info.sample_rate;
        int const orig_ch = stream_info.channels;
        int const orig_bps = stream_info.bps;

        uint64_t seek_start = 0;
        uint64_t seek_end = static_cast<uint64_t>(stream_info.samples);
        if (has_seek) {
            if (!parse_seek_range(seek_spec, orig_sr, static_cast<uint64_t>(stream_info.samples), seek_start,
                                  seek_end)) {
                std::cerr << "Error: invalid --seek range '" << seek_spec << "' (stream has " << stream_info.samples
                          << " samples at " << orig_sr << " Hz).\n";
                return 1;
            }
        }

        // Resolve optional hybrid .takc correction file (streamed incrementally in O(frame) memory).
        std::string corr_path;
        if (!no_correction) {
            if (!explicit_corr_file.empty()) {
                corr_path = explicit_corr_file;
            } else if (!from_stdin) {
                std::string const cand = input_file + "c";
                std::error_code ec;
                if (std::filesystem::exists(cand, ec)) {
                    corr_path = cand;
                } else if (require_correction) {
                    std::cerr << "Error: correction file '" << cand << "' not found.\n";
                    return 1;
                }
            } else if (require_correction) {
                std::cerr << "Error: pass -c=<path> to supply a .takc correction file when reading from stdin.\n";
                return 1;
            }
        }

        bool const use_corr = !corr_path.empty();
        std::ifstream corr_file;
        TakcHeader takc_hdr;
        Metadata corr_md;
        uint64_t corr_audio_len = 0;
        StreamInfo corr_stream_info{};
        if (use_corr) {
            corr_file.open(corr_path, std::ios::binary);
            if (!corr_file) {
                std::cerr << "Failed to open correction file '" << corr_path << "'.\n";
                return 1;
            }
            corr_file.seekg(0, std::ios::end);
            std::streampos const cend = corr_file.tellg();
            if (cend < static_cast<std::streampos>(kTakcHeaderSize + 8)) {
                std::cerr << "Invalid TAKC correction file: file too small.\n";
                return 1;
            }
            uint64_t const csize = static_cast<uint64_t>(cend);
            uint8_t hdr_buf[kTakcHeaderSize + 4]{};
            corr_file.seekg(0, std::ios::beg);
            corr_file.read(reinterpret_cast<char *>(hdr_buf), static_cast<std::streamsize>(kTakcHeaderSize));
            if (!corr_file || static_cast<size_t>(corr_file.gcount()) != kTakcHeaderSize) {
                std::cerr << "Failed to read correction file '" << corr_path << "'.\n";
                return 1;
            }
            std::string cerr;
            if (!parse_takc_header(hdr_buf, kTakcHeaderSize + 4, takc_hdr, cerr)) {
                std::cerr << "Invalid TAKC correction file: " << cerr << ".\n";
                return 1;
            }
            uint64_t const corr_tak_size = csize - kTakcHeaderSize;
            if (!parse_metadata_stream(corr_file, corr_tak_size, corr_md, cerr, true)) {
                if (cerr == "not a TAK file") {
                    std::cerr << "Invalid TAKC correction file: missing embedded TAK stream.\n";
                } else {
                    std::cerr << "Invalid TAKC correction stream: " << cerr << ".\n";
                }
                return 1;
            }
            if (!corr_md.has_stream_info || corr_md.audio_start >= corr_tak_size) {
                std::cerr << "Invalid TAKC correction stream: missing stream info or audio frames.\n";
                return 1;
            }
            corr_stream_info = corr_md.stream_info;
            if (takc_hdr.bps != orig_bps || takc_hdr.channels != orig_ch || corr_stream_info.sample_rate != orig_sr ||
                corr_stream_info.channels != orig_ch || corr_stream_info.bps != orig_bps ||
                corr_stream_info.samples != stream_info.samples ||
                corr_stream_info.frame_samples != stream_info.frame_samples) {
                std::cerr << "TAKC correction file does not match the TAK stream format or length.\n";
                return 1;
            }
            if (md.has_md5 && (takc_hdr.flags & 0x02u) != 0u &&
                std::memcmp(md.md5.data(), takc_hdr.lossy_md5.data(), 16) != 0) {
                std::cerr << "TAKC correction file belongs to a different lossy TAK stream (lossy MD5 mismatch).\n";
                return 1;
            }
            uint64_t const cavail = corr_tak_size - corr_md.audio_start;
            corr_audio_len = (corr_md.has_audio_size && corr_md.audio_size <= cavail) ? corr_md.audio_size : cavail;
        }

        unsigned const hc = std::thread::hardware_concurrency();
        int const auto_threads = static_cast<int>(std::clamp(hc == 0u ? 1u : hc, 1u, 16u));
        int const num_threads = (threads > 0) ? std::min(threads, 64) : auto_threads;
        bool const use_parallel = (num_threads > 1) && !use_corr && !has_seek && !trace::on();

        BufferedTakReader main_reader(*in_stream, audio_len,
                                      use_parallel ? (size_t{4} * 1024u * 1024u) : BufferedTakReader::kDefaultMinUnread,
                                      use_parallel ? (size_t{512} * 1024u) : BufferedTakReader::kDefaultReadChunk);
        std::unique_ptr<BufferedTakReader> corr_reader;
        if (use_corr) {
            corr_reader = std::make_unique<BufferedTakReader>(corr_file, corr_audio_len);
        }

        // Optional sample-accurate random-access seek before decoding.
        if (has_seek) {
            SeekIndex::SeekTarget st_main{};
            if (!md.seek_index.resolve_sample(in_file, md.audio_start, audio_len, stream_info, seek_start, st_main)) {
                std::cerr << "Seek error: could not locate target sample " << seek_start << ".\n";
                return 1;
            }
            uint64_t const main_end_abs = md.audio_start + audio_len;
            if (!main_reader.seek_and_reset(st_main.abs_offset, main_end_abs - st_main.abs_offset)) {
                std::cerr << "Seek error: failed to reposition input stream.\n";
                return 1;
            }
            if (use_corr) {
                SeekIndex::SeekTarget st_corr{};
                uint64_t const c_audio_abs = kTakcHeaderSize + corr_md.audio_start;
                if (!corr_md.seek_index.resolve_sample(corr_file, c_audio_abs, corr_audio_len, corr_stream_info,
                                                       seek_start, st_corr)) {
                    std::cerr << "Seek error: could not locate target sample in TAKC stream.\n";
                    return 1;
                }
                uint64_t const c_end_abs = c_audio_abs + corr_audio_len;
                if (!corr_reader->seek_and_reset(st_corr.abs_offset, c_end_abs - st_corr.abs_offset)) {
                    std::cerr << "Seek error: failed to reposition TAKC stream.\n";
                    return 1;
                }
                // Align both streams to target_frame by stepping past any earlier index anchor frames.
                Decoder skip_dec;
                auto advance_to_frame = [&](BufferedTakReader &rdr, StreamInfo &si, uint32_t cur_f,
                                            uint32_t tgt_f) -> bool {
                    while (cur_f < tgt_f) {
                        rdr.ensure();
                        auto sp = rdr.available();
                        if (sp.size() < 2 || sp[0] != 0xFF || sp[1] != 0xA0) return false;
                        size_t const c = skip_dec.decode_frame_in_place(sp, si);
                        if (c == 0 || c > sp.size()) return false;
                        rdr.consume(c);
                        cur_f = static_cast<uint32_t>(si.frame_num) + 1u;
                    }
                    return true;
                };
                try {
                    if (!advance_to_frame(main_reader, stream_info, st_main.start_frame, st_main.target_frame) ||
                        !advance_to_frame(*corr_reader, corr_stream_info, st_corr.start_frame, st_corr.target_frame)) {
                        std::cerr << "Seek error: failed to align TAK and TAKC frames.\n";
                        return 1;
                    }
                } catch (const std::exception &e) {
                    std::cerr << "Seek error during frame alignment: " << e.what() << "\n";
                    return 1;
                }
            }
        }

        // The audio goes to a sidecar file that only replaces the destination once
        // the whole stream has decoded and verified, so a failure cannot destroy an
        // existing file that -overwrite was allowed to replace.
        PartialOutputFile guard;

        bool const direct_out = (hashes != nullptr && hashes->direct_output);
        std::optional<HashingOutputStreambuf> hash_out_buf;
        std::unique_ptr<std::ostream> hash_out_stream;
        std::ofstream file_os;
        std::vector<char> out_io_buf;
        std::string temp_path;
        std::ostream *out_os = nullptr;
        bool const use_stored_wave_hdr = md.has_wave_data && !has_seek;
        uint64_t initial_wav_data_bytes = 0;
        if (!test_only) {
            if (to_stdout) {
                out_os = &std::cout;
            } else {
                temp_path = direct_out ? output_file : make_sibling_temp_path(output_file);
                if (!direct_out) guard.track(temp_path);
                if (use_hash_out) {
                    hash_out_buf.emplace(dual_ptr);
                    if (!hash_out_buf->open(path_from_utf8(temp_path))) {
                        std::cerr << "Failed to open output file.\n";
                        return 1;
                    }
                    hash_out_stream = std::make_unique<std::ostream>(&(*hash_out_buf));
                    out_os = hash_out_stream.get();
                } else {
                    out_io_buf.resize(size_t{512} * 1024u);
                    file_os.rdbuf()->pubsetbuf(out_io_buf.data(), static_cast<std::streamsize>(out_io_buf.size()));
                    file_os.open(path_from_utf8(temp_path), std::ios::binary);
                    if (!file_os) {
                        std::cerr << "Failed to open output file.\n";
                        return 1;
                    }
                    out_os = &file_os;
                }
            }

            if (use_stored_wave_hdr) {
                out_os->write(reinterpret_cast<const char *>(md.wave_head.data()),
                              static_cast<std::streamsize>(md.wave_head.size()));
            } else {
                uint64_t const out_samples =
                    has_seek ? (seek_end - seek_start) : static_cast<uint64_t>(stream_info.samples);
                initial_wav_data_bytes = out_samples * static_cast<uint64_t>(stream_info.channels) *
                                         static_cast<uint64_t>(stream_info.bps / 8);
                if (!write_wav_header(*out_os, stream_info.sample_rate, stream_info.channels, stream_info.bps,
                                      static_cast<uint32_t>(stream_info.ch_layout), initial_wav_data_bytes)) {
                    return 1;
                }
            }
        }

        trace::state().frame = -1;
        Decoder decoder;
        Decoder corr_decoder;
        takenc::MD5 decoded_md5;
        takenc::MD5 lossy_md5;
        takenc::MD5 err_md5;
        int64_t total_samples_written = 0;
        int64_t corr_samples_decoded = 0;
        int64_t frames_decoded = 0;
        bool saw_last_frame = false;
        bool corr_saw_last_frame = false;

        std::vector<uint8_t> pcm_buf;
        std::vector<uint8_t> lossy_pcm_buf;
        std::vector<uint8_t> err_pcm_buf;
        std::vector<std::vector<int32_t>> restored_channels;
        bool const need_pcm_bytes = (!test_only) || check_md5 || (use_corr && !has_seek);

        struct ParallelTakPool {
            struct Slot {
                bool ok = false;
                size_t consumed = 0;
                int nb_samples = 0;
                StreamInfo info{};
                std::vector<uint8_t> pcm_buf;
            };
            std::vector<std::thread> workers;
            std::vector<Slot> slots;
            std::vector<size_t> cand_offsets;
            std::span<const uint8_t> cur_audio;
            StreamInfo base_si{};
            int orig_sr = 0;
            int orig_ch = 0;
            int orig_bps = 0;
            bool need_pcm = false;
            size_t n_dispatch = 0;

            std::atomic<size_t> next_idx{0};
            std::mutex mtx;
            std::condition_variable cv_start;
            std::condition_variable cv_done;
            uint64_t generation = 0;
            size_t active_workers = 0;
            bool stop = false;
            bool started = false;

            void start(int total_threads) {
                if (started || total_threads <= 1) return;
                started = true;
                int const n_helpers = total_threads - 1;
                workers.reserve(static_cast<size_t>(n_helpers));
                for (int t = 0; t < n_helpers; ++t) {
                    workers.emplace_back([this]() {
                        Decoder dec;
                        uint64_t seen_gen = 0;
                        for (;;) {
                            {
                                std::unique_lock<std::mutex> lk(mtx);
                                cv_start.wait(lk, [&]() { return stop || generation != seen_gen; });
                                if (stop) return;
                                seen_gen = generation;
                            }
                            work(dec);
                            {
                                std::lock_guard<std::mutex> lk(mtx);
                                if (--active_workers == 0) {
                                    cv_done.notify_one();
                                }
                            }
                        }
                    });
                }
            }

            void work(Decoder &dec) {
                for (;;) {
                    size_t const k = next_idx.fetch_add(1u, std::memory_order_relaxed);
                    if (k >= n_dispatch) break;
                    auto &slot = slots[k];
                    slot.ok = false;
                    slot.consumed = 0;
                    slot.nb_samples = 0;
                    try {
                        StreamInfo si = base_si;
                        size_t const off = cand_offsets[k];
                        size_t const c = dec.decode_frame_in_place(cur_audio.subspan(off), si);
                        if (c == 0 || off + c > cur_audio.size()) continue;
                        if (si.sample_rate != orig_sr || si.channels != orig_ch || si.bps != orig_bps) continue;
                        const auto &ch = dec.decoded_channels();
                        int const ns = ch.empty() ? 0 : static_cast<int>(ch[0].size());
                        slot.consumed = c;
                        slot.nb_samples = ns;
                        slot.info = si;
                        if (need_pcm && ns > 0) {
                            pack_channels_to_pcm(ch, ns, si.channels, orig_bps, slot.pcm_buf, 0);
                        }
                        slot.ok = true;
                    } catch (...) {
                        slot.ok = false;
                    }
                }
            }

            void run_batch(Decoder &main_dec, std::span<const uint8_t> audio, const StreamInfo &si_base, size_t count,
                           int total_threads) {
                start(total_threads);
                if (slots.size() < count) slots.resize(count);
                cur_audio = audio;
                base_si = si_base;
                n_dispatch = count;
                next_idx.store(0u, std::memory_order_relaxed);
                {
                    std::lock_guard<std::mutex> lk(mtx);
                    active_workers = workers.size();
                    ++generation;
                }
                cv_start.notify_all();
                work(main_dec);
                {
                    std::unique_lock<std::mutex> lk(mtx);
                    cv_done.wait(lk, [&]() { return active_workers == 0; });
                }
            }

            ~ParallelTakPool() {
                if (!started) return;
                {
                    std::lock_guard<std::mutex> lk(mtx);
                    stop = true;
                }
                cv_start.notify_all();
                for (auto &w : workers) {
                    if (w.joinable()) w.join();
                }
            }
        };

        ParallelTakPool par_pool;
        par_pool.orig_sr = orig_sr;
        par_pool.orig_ch = orig_ch;
        par_pool.orig_bps = orig_bps;
        par_pool.need_pcm = need_pcm_bytes;

        for (;;) {
            if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) return 1;
            main_reader.ensure();
            std::span<const uint8_t> const audio = main_reader.available();
            if (audio.empty()) break;

            if (audio.size() < 2 || audio[0] != 0xFF || audio[1] != 0xA0) {
                std::cerr << "Decode error: missing frame sync at offset " << main_reader.total_consumed() << ".\n";
                return 1;
            }

            if (use_parallel && audio.size() >= 16) {
                // Scan CRC-24-validated monotonic frame headers inside the read-ahead window
                // and decode the batch in parallel, verifying exact byte chaining on commit.
                StreamInfo h0 = stream_info;
                bool h0_ok = false;
                try {
                    BitStreamReader gb0(audio.subspan(0, std::min<size_t>(128u, audio.size())));
                    Decoder::decode_frame_header(gb0, h0);
                    h0_ok = (h0.sample_rate == orig_sr && h0.channels == orig_ch && h0.bps == orig_bps);
                } catch (...) {
                    h0_ok = false;
                }
                if (h0_ok && (h0.flags & constants::FRAME_FLAG_IS_LAST) == 0) {
                    size_t const max_batch = static_cast<size_t>(num_threads) * 8u;
                    par_pool.cand_offsets.clear();
                    par_pool.cand_offsets.push_back(0u);
                    uint32_t next_fno = (static_cast<uint32_t>(h0.frame_num) + 1u) & 0x1FFFFFu;
                    bool const at_eof = main_reader.eof_reached();

                    size_t pos = 8u;
                    while (pos + 8u <= audio.size() && par_pool.cand_offsets.size() < max_batch) {
                        const void *hit = std::memchr(audio.data() + pos, 0xFF, audio.size() - pos - 7u);
                        if (hit == nullptr) break;
                        pos = static_cast<size_t>(static_cast<const uint8_t *>(hit) - audio.data());
                        if (audio[pos + 1u] != 0xA0u) {
                            ++pos;
                            continue;
                        }
                        StreamInfo ht = stream_info;
                        bool h_ok = false;
                        try {
                            BitStreamReader gbt(audio.subspan(pos, std::min<size_t>(128u, audio.size() - pos)));
                            Decoder::decode_frame_header(gbt, ht);
                            h_ok = (ht.frame_num == static_cast<int>(next_fno) && ht.sample_rate == orig_sr &&
                                    ht.channels == orig_ch && ht.bps == orig_bps);
                        } catch (...) {
                            h_ok = false;
                        }
                        if (h_ok) {
                            par_pool.cand_offsets.push_back(pos);
                            next_fno = (next_fno + 1u) & 0x1FFFFFu;
                            if ((ht.flags & constants::FRAME_FLAG_IS_LAST) != 0) {
                                break;
                            }
                            pos += 8u;
                        } else {
                            ++pos;
                        }
                    }

                    size_t const n_cand = par_pool.cand_offsets.size();
                    size_t const n_dispatch = at_eof ? n_cand : (n_cand > 1u ? n_cand - 1u : 0u);
                    if (n_dispatch >= 2u) {
                        par_pool.run_batch(decoder, audio, stream_info, n_dispatch, num_threads);
                        size_t batch_consumed = 0;
                        bool all_chained = true;
                        for (size_t k = 0; k < n_dispatch; ++k) {
                            const auto &slot = par_pool.slots[k];
                            bool const is_last = slot.ok && ((slot.info.flags & constants::FRAME_FLAG_IS_LAST) != 0);
                            bool const chains =
                                slot.ok && (is_last || k + 1u >= n_cand ||
                                            par_pool.cand_offsets[k] + slot.consumed == par_pool.cand_offsets[k + 1u]);
                            if (!chains) {
                                all_chained = false;
                                break;
                            }
                            batch_consumed = par_pool.cand_offsets[k] + slot.consumed;
                            stream_info = slot.info;
                            if (need_pcm_bytes && slot.nb_samples > 0) {
                                if (!test_only) {
                                    out_os->write(reinterpret_cast<const char *>(slot.pcm_buf.data()),
                                                  static_cast<std::streamsize>(slot.pcm_buf.size()));
                                }
                                if (check_md5) {
                                    decoded_md5.update(slot.pcm_buf.data(), slot.pcm_buf.size());
                                }
                            }
                            total_samples_written += slot.nb_samples;
                            ++frames_decoded;
                            if (is_last) {
                                saw_last_frame = true;
                                break;
                            }
                        }
                        if (batch_consumed > 0) {
                            main_reader.consume(batch_consumed);
                            if (saw_last_frame) break;
                            if (all_chained) continue;
                            // Fall through on the next iteration to decode the unchained frame sequentially.
                            continue;
                        }
                    }
                }
            }
            try {
                size_t const consumed = decoder.decode_frame_in_place(audio, stream_info);
                if (consumed == 0 || consumed > audio.size()) {
                    throw std::runtime_error("invalid frame length");
                }
                if (stream_info.sample_rate != orig_sr || stream_info.channels != orig_ch ||
                    stream_info.bps != orig_bps) {
                    throw std::runtime_error("stream format changed mid-stream");
                }
                main_reader.consume(consumed);

                const auto &decoded_channels = decoder.decoded_channels();
                int const nb_samples = decoded_channels.empty() ? 0 : static_cast<int>(decoded_channels[0].size());
                int const channels = stream_info.channels;

                // Sample window for partial --seek decoding.
                uint64_t const f_sample_start =
                    static_cast<uint64_t>(stream_info.frame_num) * static_cast<uint64_t>(stream_info.frame_samples);
                uint64_t const f_sample_end = f_sample_start + static_cast<uint64_t>(nb_samples);
                int slice_start = 0;
                int slice_count = nb_samples;
                if (has_seek) {
                    if (f_sample_end <= seek_start) {
                        slice_count = 0;
                    } else if (f_sample_start >= seek_end) {
                        break;
                    } else {
                        uint64_t const lo = std::max(f_sample_start, seek_start);
                        uint64_t const hi = std::min(f_sample_end, seek_end);
                        slice_start = static_cast<int>(lo - f_sample_start);
                        slice_count = static_cast<int>(hi - lo);
                    }
                }

                if (use_corr) {
                    corr_reader->ensure();
                    std::span<const uint8_t> const ca = corr_reader->available();
                    if (ca.size() < 2 || ca[0] != 0xFF || ca[1] != 0xA0) {
                        throw std::runtime_error("missing TAKC frame sync");
                    }
                    size_t const corr_consumed = corr_decoder.decode_frame_in_place(ca, corr_stream_info);
                    if (corr_consumed == 0 || corr_consumed > ca.size()) {
                        throw std::runtime_error("invalid TAKC frame length");
                    }
                    if (corr_stream_info.sample_rate != orig_sr || corr_stream_info.channels != orig_ch ||
                        corr_stream_info.bps != orig_bps) {
                        throw std::runtime_error("TAKC stream format changed mid-stream");
                    }
                    corr_reader->consume(corr_consumed);

                    const auto &corr_channels = corr_decoder.decoded_channels();
                    int const corr_nb = corr_channels.empty() ? 0 : static_cast<int>(corr_channels[0].size());
                    if (corr_nb != nb_samples) {
                        throw std::runtime_error("TAKC frame sample count mismatch");
                    }
                    corr_samples_decoded += corr_nb;
                    if ((corr_stream_info.flags & constants::FRAME_FLAG_IS_LAST) != 0) {
                        corr_saw_last_frame = true;
                    }

                    if (nb_samples > 0 && (slice_count > 0 || !has_seek)) {
                        if (!has_seek) {
                            pack_channels_to_pcm(decoded_channels, nb_samples, channels, orig_bps, lossy_pcm_buf);
                            lossy_md5.update(lossy_pcm_buf.data(), lossy_pcm_buf.size());

                            if (check_md5 && corr_md.has_md5) {
                                pack_channels_to_pcm(corr_channels, nb_samples, channels, orig_bps, err_pcm_buf);
                                err_md5.update(err_pcm_buf.data(), err_pcm_buf.size());
                            }
                        }

                        restored_channels.resize(static_cast<size_t>(channels));
                        for (int c = 0; c < channels; ++c) {
                            auto &dst_ch = restored_channels[static_cast<size_t>(c)];
                            dst_ch.resize(static_cast<size_t>(nb_samples));
                            const int32_t *lp = decoded_channels[static_cast<size_t>(c)].data();
                            const int32_t *ep = corr_channels[static_cast<size_t>(c)].data();
                            int32_t *rp = dst_ch.data();
                            for (int s = 0; s < nb_samples; ++s) {
                                rp[s] = wrap_bps_add(lp[s], ep[s], orig_bps);
                            }
                        }

                        if (slice_count > 0) {
                            pack_channels_to_pcm(restored_channels, slice_count, channels, orig_bps, pcm_buf,
                                                 slice_start);
                            if (!test_only) {
                                out_os->write(reinterpret_cast<const char *>(pcm_buf.data()),
                                              static_cast<std::streamsize>(pcm_buf.size()));
                            }
                            if (!has_seek) {
                                decoded_md5.update(pcm_buf.data(), pcm_buf.size());
                            }
                        }
                    }
                } else if (need_pcm_bytes && slice_count > 0) {
                    pack_channels_to_pcm(decoded_channels, slice_count, channels, orig_bps, pcm_buf, slice_start);
                    if (!test_only) {
                        out_os->write(reinterpret_cast<const char *>(pcm_buf.data()),
                                      static_cast<std::streamsize>(pcm_buf.size()));
                    }
                    if (check_md5 && !has_seek) {
                        decoded_md5.update(pcm_buf.data(), pcm_buf.size());
                    }
                }

                total_samples_written += slice_count;
                ++frames_decoded;
                // Nothing after the last frame is audio: tags and trailing data
                // must not be mistaken for another frame.
                if ((stream_info.flags & constants::FRAME_FLAG_IS_LAST) != 0) {
                    saw_last_frame = true;
                    break;
                }
                if (has_seek && f_sample_end >= seek_end) {
                    break;
                }
            } catch (const std::exception &e) {
                std::cerr << "Decode error at frame offset " << main_reader.total_consumed() << ": " << e.what()
                          << "\n";
                return 1; // the guard removes the partial output file
            }
        }

        if (frames_decoded == 0) {
            std::cerr << "No decodable audio frames found.\n";
            return 1;
        }

        // A stream cut at a frame boundary decodes cleanly frame by frame; only the
        // missing last-frame marker and the sample count give it away.
        if (!has_seek) {
            if (!saw_last_frame) {
                std::cerr << "Invalid TAK file: no last-frame marker (stream is truncated).\n";
                return 1;
            }
            if (total_samples_written != stream_info.samples) {
                std::cerr << "Invalid TAK file: decoded " << total_samples_written
                          << " samples but the stream declares " << stream_info.samples << ".\n";
                return 1;
            }
            if (use_corr) {
                if (!corr_saw_last_frame || corr_samples_decoded != corr_stream_info.samples) {
                    std::cerr << "Invalid TAKC correction stream: truncated or sample count mismatch.\n";
                    return 1;
                }
            }
        } else if (static_cast<uint64_t>(total_samples_written) != (seek_end - seek_start)) {
            std::cerr << "Seek decode incomplete: wrote " << total_samples_written << " of " << (seek_end - seek_start)
                      << " requested samples.\n";
            return 1;
        }

        const uint64_t data_bytes = static_cast<uint64_t>(total_samples_written) *
                                    static_cast<uint64_t>(stream_info.channels) *
                                    static_cast<uint64_t>(stream_info.bps / 8);

        if (!test_only) {
            if (use_stored_wave_hdr) {
                // Reproduce the original file's trailing bytes (foreign chunks after
                // the PCM payload, or the odd-length pad byte).
                if (!md.wave_tail.empty()) {
                    out_os->write(reinterpret_cast<const char *>(md.wave_tail.data()),
                                  static_cast<std::streamsize>(md.wave_tail.size()));
                }
            } else {
                if ((data_bytes & 1u) != 0) {
                    const char pad = 0;
                    out_os->write(&pad, 1);
                }
                if (!to_stdout && data_bytes != initial_wav_data_bytes) {
                    out_os->seekp(0);
                    if (!write_wav_header(*out_os, stream_info.sample_rate, stream_info.channels, stream_info.bps,
                                          static_cast<uint32_t>(stream_info.ch_layout), data_bytes)) {
                        return 1;
                    }
                }
            }
        }

        if (use_corr && !has_seek) {
            lossy_md5.finalize();
            decoded_md5.finalize();
            if ((takc_hdr.flags & 0x02u) != 0u &&
                std::memcmp(lossy_md5.digest().data(), takc_hdr.lossy_md5.data(), 16) != 0) {
                std::cerr << "TAKC mismatch: decoded lossy MD5 " << hex16(lossy_md5.digest())
                          << " does not match correction file " << hex16(takc_hdr.lossy_md5) << ".\n";
                return 1;
            }
            if (check_md5 && md.has_md5 && std::memcmp(lossy_md5.digest().data(), md.md5.data(), 16) != 0) {
                std::cerr << "MD5 mismatch on lossy TAK stream: stored " << hex16(md.md5) << ", decoded "
                          << hex16(lossy_md5.digest()) << ".\n";
                return 1;
            }
            if (check_md5 && corr_md.has_md5) {
                err_md5.finalize();
                if (std::memcmp(err_md5.digest().data(), corr_md.md5.data(), 16) != 0) {
                    std::cerr << "MD5 mismatch on TAKC residual stream: stored " << hex16(corr_md.md5) << ", decoded "
                              << hex16(err_md5.digest()) << ".\n";
                    return 1;
                }
            }
            if ((takc_hdr.flags & 0x01u) != 0u &&
                std::memcmp(decoded_md5.digest().data(), takc_hdr.orig_md5.data(), 16) != 0) {
                std::cerr << "TAKC restoration MD5 mismatch: expected original " << hex16(takc_hdr.orig_md5)
                          << ", restored " << hex16(decoded_md5.digest()) << ".\n";
                return 1;
            }
            if (!quiet) {
                std::cout << "Hybrid lossless restoration verified (TAKC): original MD5 " << hex16(decoded_md5.digest())
                          << "\n";
            }
        } else if (check_md5 && !has_seek) {
            decoded_md5.finalize();
            std::string const decoded = hex16(decoded_md5.digest());
            if (!md.has_md5) {
                std::cerr << "No MD5 is stored in this stream; it was not verified.\n";
            } else if (std::memcmp(decoded_md5.digest().data(), md.md5.data(), 16) != 0) {
                std::cerr << "MD5 mismatch: stored " << hex16(md.md5) << ", decoded " << decoded << ".\n";
                return 1;
            } else if (!quiet) {
                std::cout << "MD5 verified: " << decoded << "\n";
            }
        }

        if (!test_only) {
            if (to_stdout) {
                std::cout.flush();
                if (!std::cout) {
                    std::cerr << "Failed to write WAV output to stdout.\n";
                    return 1;
                }
            } else {
                if (use_hash_out) {
                    out_os->flush();
                    bool const closed = hash_out_buf->close();
                    if (!(*out_os) || !closed) {
                        std::cerr << "Failed to write output file.\n";
                        return 1;
                    }
                } else {
                    file_os.close();
                    if (file_os.fail()) {
                        std::cerr << "Failed to write output file.\n";
                        return 1; // the guard removes the partial sidecar file
                    }
                }

                if (!direct_out) {
                    try {
                        atomic_replace_file(temp_path, output_file);
                    } catch (const std::exception &e) {
                        std::cerr << "Failed to replace output file: " << e.what() << "\n";
                        return 1; // the guard removes the temporary sibling file
                    }
                    guard.keep();
                }
                if (use_hash_out) {
                    std::error_code sz_ec;
                    uintmax_t const out_sz = std::filesystem::file_size(path_from_utf8(output_file), sz_ec);
                    if (!sz_ec) {
                        (void)hash_out_buf->finish(static_cast<uint64_t>(out_sz), hashes->output_hash);
                    }
                }
            }
        }

        // From a pipe, the tags of a .tak file are not read in any case.
        uint64_t audio_end = md.audio_start + (has_seek ? audio_len : main_reader.total_consumed());
        if (has_seek && !md.has_audio_size) {
            audio_end = find_audio_end(in_file, md.audio_start, audio_end, md.stream_info);
        }
        if (!from_stdin && takenc::ApeTagReader::is_cut_off(*in_stream, audio_end)) {
            std::string const text =
                "Warning: the file ends within its tag block, so its tags and pictures cannot be read";
            if (warning != nullptr) {
                *warning = text;
            } else {
                std::cerr << text << " (" << input_file << ").\n";
            }
        }
        if (use_hash_in) {
            (void)hash_in_buf->finish(hashes->expected_source_size, hashes->source_correction, hashes->source_hash,
                                      hashes->sample_hash);
        }

        if (!quiet) {
            if (test_only) {
                std::cout << "Integrity test passed: " << frames_decoded << " frames, " << total_samples_written
                          << " samples.\n";
            } else {
                std::cout << (use_corr ? "Successfully restored lossless WAV from TAK + TAKC.\n"
                                       : "Successfully decoded TAK file to WAV.\n")
                          << "Decoded " << total_samples_written << " samples.\n";
            }
            std::cout << "Codec config: " << stream_info.sample_rate << "Hz, " << stream_info.channels << " channels, "
                      << stream_info.bps << " bits per sample.\n";
        }

        return 0;
    }

    // -v: decode the stream that was just written and compare what comes back with

    std::map<std::string, std::string> extract_tak_ape_tags(const std::string &tak_path) {
        std::map<std::string, std::string> out;
        std::ifstream ifs(tak_path, std::ios::binary);
        if (!ifs) return out;
        takenc::ApeTag const ape = takenc::ApeTagReader::read_from_stream(ifs);
        for (const auto &it : ape.items) {
            if (!it.key.empty()) {
                out[it.key] = std::string(reinterpret_cast<const char *>(it.value.data()), it.value.size());
            }
        }
        return out;
    }

    StreamInfo check_tak_header(const std::string &tak_path, std::string *md5_out) {
        std::ifstream ifs(tak_path, std::ios::binary | std::ios::ate);
        if (!ifs) throw std::runtime_error("cannot open input file: " + tak_path);
        auto const size = static_cast<uint64_t>(ifs.tellg());
        ifs.seekg(0, std::ios::beg);
        Metadata md;
        std::string err;
        if (!parse_metadata_stream(ifs, size, md, err, true)) throw std::runtime_error("invalid TAK file: " + err);
        if (!md.has_stream_info || md.audio_start >= size) throw std::runtime_error("invalid TAK file: no audio");
        if (md5_out != nullptr) *md5_out = md.has_md5 ? hex16(md.md5) : std::string();
        return md.stream_info;
    }

    bool tak_file_has_wave_meta(const std::string &tak_path) {
        std::ifstream ifs(tak_path, std::ios::binary);
        if (!ifs) return false;
        ifs.seekg(0, std::ios::end);
        auto const endp = ifs.tellg();
        if (endp < 8) return false;
        ifs.seekg(0, std::ios::beg);
        Metadata md;
        std::string err;
        if (!parse_metadata_stream(ifs, static_cast<uint64_t>(endp), md, err, true)) return false;
        return md.has_wave_data;
    }

} // namespace takc_cli
