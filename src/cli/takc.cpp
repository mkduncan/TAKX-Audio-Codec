// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/cli/takc.cpp
#include <iostream>
#include <iomanip>
#include <chrono>
#include <string>
#include <fstream>
#include <vector>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <cerrno>
#include <span>
#include <array>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

#include <cmath>
#include <limits>
#include "tak_encoder/encoder.hpp"
#include "tak_encoder/ape_tag.hpp"
#include "tak_encoder/md5.hpp"
#include "tak_encoder/wav_reader.hpp"
#include "tak_decoder/decoder.hpp"
#include "tak_decoder/constants.hpp"
#include "tak_decoder/bitstream.hpp"
#include "tak_decoder/seek_index.hpp"
#include "tak_decoder/simd_dot.hpp"
#include "tak_decoder/tak_crc.hpp"
#include "tak_decoder/trace.hpp"
#include "takx/takx_codec.hpp"
#include "tak_io/audio_transcoder.hpp"

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
static void set_binary_mode(FILE *stream) {
    _setmode(_fileno(stream), _O_BINARY);
}
#else
static void set_binary_mode(FILE *) {}
#endif

using namespace takdecomp;

// Strict integer flag value: decimal digits only, within [lo, hi].
static bool parse_flag_int(const std::string &text, int lo, int hi, int &out) {
    if (text.empty() || text[0] < '0' || text[0] > '9') return false;
    char *end = nullptr;
    errno = 0;
    long const value = std::strtol(text.c_str(), &end, 10);
    if (end != text.c_str() + text.size() || errno == ERANGE || value < lo || value > hi) return false;
    out = static_cast<int>(value);
    return true;
}

// Little-endian metadata/WAV helpers (host-endian independent).
static uint32_t le24(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16);
}

static void write_le16(std::ostream &os, uint16_t v) {
    uint8_t const b[2] = {
        static_cast<uint8_t>(v & 0xFFu),
        static_cast<uint8_t>((v >> 8) & 0xFFu)
    };
    os.write(reinterpret_cast<const char *>(b), 2);
}

static void write_le32(std::ostream &os, uint32_t v) {
    uint8_t const b[4] = {
        static_cast<uint8_t>(v & 0xFFu),
        static_cast<uint8_t>((v >> 8) & 0xFFu),
        static_cast<uint8_t>((v >> 16) & 0xFFu),
        static_cast<uint8_t>((v >> 24) & 0xFFu)
    };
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
                                (static_cast<uint32_t>(data[41]) << 8) |
                                static_cast<uint32_t>(data[42]);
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

static bool process_metadata_block(MetaDataType type, const uint8_t *p, uint32_t size,
                                   Metadata &md, std::string &err) {
    // The blocks that shape the decoded output are CRC-protected: their
    // contents are trusted below, so a mismatch must stop the decode.
    if (type == MetaDataType::StreamInfo || type == MetaDataType::SimpleWaveData ||
        type == MetaDataType::LastFrame || type == MetaDataType::Md5 ||
        type == MetaDataType::Encoder) {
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
static bool parse_metadata_stream(std::istream &is, uint64_t stream_size, Metadata &md,
                                  std::string &err, bool is_seekable = true) {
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
static bool write_wav_header(std::ostream &os, const int sample_rate, const int channels,
                             const int bps, uint32_t channel_mask, const uint64_t data_size) {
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
    const uint32_t byte_rate = static_cast<uint32_t>(sample_rate) *
                               static_cast<uint32_t>(channels) *
                               static_cast<uint32_t>(bps / 8);
    write_le32(os, byte_rate);
    write_le16(os, static_cast<uint16_t>(channels * (bps / 8)));
    write_le16(os, static_cast<uint16_t>(bps));

    if (extensible) {
        write_le16(os, 22u);
        write_le16(os, static_cast<uint16_t>(bps));
        write_le32(os, channel_mask);
        const uint8_t subformat[16] = { 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                                        0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 };
        os.write(reinterpret_cast<const char *>(subformat), 16);
    }

    os.write("data", 4);
    write_le32(os, use_rf64 ? 0xFFFFFFFFu : static_cast<uint32_t>(data_size));
    return os.good();
}

static std::string hex16(const std::array<uint8_t, 16> &digest) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (const uint8_t byte : digest) {
        out += digits[byte >> 4];
        out += digits[byte & 0x0f];
    }
    return out;
}

// Deletes the sidecar output file unless the decode completed successfully, so
// a damaged or truncated input cannot leave a plausible-looking partial WAV.
// This is the backstop for failures before the rename; it must be declared
// before the output stream so the stream is closed before the file is removed.
class PartialOutputFile {
public:
    void track(std::string path) { path_ = std::move(path); }

    void keep() { path_.clear(); }

    ~PartialOutputFile() {
        if (!path_.empty()) {
            std::remove(path_.c_str());
        }
    }

private:
    std::string path_;
};

static void print_version() {
    std::cout << "TAKC 2.3.3 / TAK-X " << takx::kFormatVersionString
              << " (TAKX Audio Codec " << takx::kVersionString << ")\n"
              << "TAKX Audio Codec " << takx::kVersionString << ", " << (sizeof(void *) * 8) << " bit\n";
}

// Reports what a stream contains without reading or decoding the audio frames:
// only the metadata blocks at the front of the file (or stdin) are read and CRC-checked.
static int do_file_info(const std::string &input_file, bool no_correction = false,
                        const std::string &explicit_corr_file = {}) {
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
    uint64_t const audio_bytes = (md.has_audio_size && (!has_file_size || md.audio_size <= available))
                                     ? md.audio_size
                                     : available;
    double const pcm_bytes = static_cast<double>(si.samples) * si.channels * (si.bps / 8);
    double const compression = (pcm_bytes > 0 && audio_bytes > 0) ? 100.0 * static_cast<double>(audio_bytes) / pcm_bytes : 0.0;
    int64_t const frames = si.frame_samples > 0 ? (si.samples + si.frame_samples - 1) / si.frame_samples : 0;
    double const seconds = si.sample_rate > 0 ? static_cast<double>(si.samples) / si.sample_rate : 0.0;
    int const frame_ms = si.sample_rate > 0
                             ? static_cast<int>(static_cast<int64_t>(si.frame_samples) * 1000 / si.sample_rate)
                             : 0;

    auto line = [](const char *label) {
        std::cout << "  " << std::left << std::setw(26) << label << std::right;
    };

    std::cout << "=== " << input_file << " ===========\n\n";
    std::cout << std::fixed << std::setprecision(2);
    line("File size:");
    if (has_file_size) {
        std::cout << static_cast<double>(file_size) / (1024.0 * 1024.0) << " MB ("
                  << file_size << " bytes)\n";
    } else {
        std::cout << "Stream (stdin)\n";
    }
    line("Header size:");
    std::cout << md.audio_start << " bytes\n";
    line("Audio data:");
    if (audio_bytes > 0) std::cout << audio_bytes << " bytes\n";
    else std::cout << "Unknown (streaming)\n";
    line("Compression:");
    if (audio_bytes > 0) std::cout << compression << " % of raw PCM\n";
    else std::cout << "Unknown (streaming)\n";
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
        if (eval_l == 1) std::cout << 'e';
        else if (eval_l == 2) std::cout << 'm';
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
                        std::cout << corr_path << " (" << corr_size << " bytes; combined "
                                  << combined_pct << " % of raw PCM)\n";
                        if ((th.flags & 0x01u) != 0u) {
                            line("Original lossless MD5:");
                            std::cout << hex16(th.orig_md5) << "\n";
                        }
                    }
                }
            }
        }
    }
    return 0;
}

static void pack_channels_to_pcm(const std::vector<std::vector<int32_t>> &decoded_channels,
                                 int nb_samples, int channels, int bps,
                                 std::vector<uint8_t> &pcm_buf, int start_sample = 0) {
    size_t const bytes_per_sample = static_cast<size_t>(bps / 8);
    size_t const frame_pcm_bytes = static_cast<size_t>(nb_samples) * static_cast<size_t>(channels) * bytes_per_sample;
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
                *dst++ = static_cast<uint8_t>(decoded_channels[static_cast<size_t>(c)][static_cast<size_t>(s)] + 0x80);
            }
        }
    } else if (bps == 16) {
        for (int s = start_sample; s < end_s; ++s) {
            for (int c = 0; c < channels; ++c) {
                uint32_t const v = static_cast<uint32_t>(decoded_channels[static_cast<size_t>(c)][static_cast<size_t>(s)]);
                *dst++ = static_cast<uint8_t>(v & 0xFFu);
                *dst++ = static_cast<uint8_t>((v >> 8) & 0xFFu);
            }
        }
    } else if (bps == 24) {
        for (int s = start_sample; s < end_s; ++s) {
            for (int c = 0; c < channels; ++c) {
                uint32_t const v = static_cast<uint32_t>(decoded_channels[static_cast<size_t>(c)][static_cast<size_t>(s)]);
                *dst++ = static_cast<uint8_t>(v & 0xFFu);
                *dst++ = static_cast<uint8_t>((v >> 8) & 0xFFu);
                *dst++ = static_cast<uint8_t>((v >> 16) & 0xFFu);
            }
        }
    }
}

static bool parse_seek_position(const std::string &token, int sample_rate, uint64_t &out_sample) {
    if (token.empty()) return false;
    bool const is_sec = (token.back() == 's' || token.back() == 'S');
    std::string const num = is_sec ? token.substr(0, token.size() - 1) : token;
    if (num.empty() || num[0] == '-') return false;
    char *end = nullptr;
    errno = 0;
    if (is_sec) {
        double const sec = std::strtod(num.c_str(), &end);
        if (end != num.c_str() + num.size() || errno == ERANGE || !std::isfinite(sec) || sec < 0.0) return false;
        out_sample = static_cast<uint64_t>(std::llround(sec * static_cast<double>(sample_rate)));
        return true;
    }
    unsigned long long const val = std::strtoull(num.c_str(), &end, 10);
    if (end != num.c_str() + num.size() || errno == ERANGE) return false;
    out_sample = static_cast<uint64_t>(val);
    return true;
}

static bool parse_seek_range(const std::string &spec, int sample_rate, uint64_t total_samples,
                             uint64_t &start_out, uint64_t &end_out) {
    size_t const colon = spec.find(':');
    std::string const s_part = (colon == std::string::npos) ? spec : spec.substr(0, colon);
    std::string const e_part = (colon == std::string::npos) ? std::string() : spec.substr(colon + 1);
    if (!parse_seek_position(s_part, sample_rate, start_out)) return false;
    if (e_part.empty()) {
        end_out = total_samples;
    } else {
        if (!parse_seek_position(e_part, sample_rate, end_out)) return false;
    }
    if (end_out > total_samples) end_out = total_samples;
    return start_out < end_out;
}

// Decodes (or, in test mode, only verifies) a stream using bounded O(frame) memory
// via BufferedTakReader.  Every frame's stored CRC-24 is checked; -md5 compares
// the decoded audio MD5 with the stored digest.  When a matching .takc hybrid
// correction file is present (unless -noc is specified), both streams are decoded
// in lockstep in O(frame) memory to restore bit-exact lossless PCM.
static int do_decode(const std::string &input_file, const std::string &output_file,
                     bool test_only, bool check_md5, bool quiet = false,
                     bool no_correction = false, const std::string &explicit_corr_file = {},
                     bool require_correction = false, const std::string &seek_spec = {},
                     int threads = 0) {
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

    std::ifstream in_file;
    std::istream *in_stream = nullptr;
    uint64_t file_size = std::numeric_limits<uint64_t>::max();
    if (from_stdin) {
        set_binary_mode(stdin);
        in_stream = &std::cin;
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

    uint64_t const available_bytes = from_stdin ? std::numeric_limits<uint64_t>::max()
                                                : (file_size - md.audio_start);
    uint64_t const audio_len = (md.has_audio_size && (from_stdin || md.audio_size <= available_bytes))
                                   ? md.audio_size
                                   : available_bytes;

    StreamInfo stream_info = md.stream_info;
    int const orig_sr = stream_info.sample_rate;
    int const orig_ch = stream_info.channels;
    int const orig_bps = stream_info.bps;

    uint64_t seek_start = 0;
    uint64_t seek_end = static_cast<uint64_t>(stream_info.samples);
    if (has_seek) {
        if (!parse_seek_range(seek_spec, orig_sr, static_cast<uint64_t>(stream_info.samples),
                              seek_start, seek_end)) {
            std::cerr << "Error: invalid --seek range '" << seek_spec << "' (stream has "
                      << stream_info.samples << " samples at " << orig_sr << " Hz).\n";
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
        if (takc_hdr.bps != orig_bps || takc_hdr.channels != orig_ch ||
            corr_stream_info.sample_rate != orig_sr || corr_stream_info.channels != orig_ch ||
            corr_stream_info.bps != orig_bps || corr_stream_info.samples != stream_info.samples ||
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
        corr_audio_len = (corr_md.has_audio_size && corr_md.audio_size <= cavail)
                             ? corr_md.audio_size
                             : cavail;
    }

    unsigned const hc = std::thread::hardware_concurrency();
    int const auto_threads = static_cast<int>(std::clamp(hc == 0u ? 1u : hc, 1u, 16u));
    int const num_threads = (threads > 0) ? std::min(threads, 32) : auto_threads;
    bool const use_parallel = (num_threads > 1) && !use_corr && !has_seek && !trace::on();

    BufferedTakReader main_reader(
        *in_stream, audio_len,
        use_parallel ? (4u * 1024u * 1024u) : BufferedTakReader::kDefaultMinUnread,
        use_parallel ? (512u * 1024u) : BufferedTakReader::kDefaultReadChunk);
    std::unique_ptr<BufferedTakReader> corr_reader;
    if (use_corr) {
        corr_reader = std::make_unique<BufferedTakReader>(corr_file, corr_audio_len);
    }

    // Optional sample-accurate random-access seek before decoding!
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
            if (!corr_md.seek_index.resolve_sample(corr_file, c_audio_abs, corr_audio_len,
                                                   corr_stream_info, seek_start, st_corr)) {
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
            auto advance_to_frame = [&](BufferedTakReader &rdr, StreamInfo &si, uint32_t cur_f, uint32_t tgt_f) -> bool {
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

    std::ofstream file_os;
    std::vector<char> out_io_buf;
    std::string temp_path;
    std::ostream *out_os = nullptr;
    bool const use_stored_wave_hdr = md.has_wave_data && !has_seek;
    if (!test_only) {
        if (to_stdout) {
            out_os = &std::cout;
        } else {
            temp_path = output_file + ".tmp";
            out_io_buf.resize(512u * 1024u);
            file_os.rdbuf()->pubsetbuf(out_io_buf.data(), static_cast<std::streamsize>(out_io_buf.size()));
            file_os.open(temp_path, std::ios::binary);
            if (!file_os) {
                std::cerr << "Failed to open output file.\n";
                return 1;
            }
            guard.track(temp_path);
            out_os = &file_os;
        }

        if (use_stored_wave_hdr) {
            out_os->write(reinterpret_cast<const char *>(md.wave_head.data()),
                          static_cast<std::streamsize>(md.wave_head.size()));
        } else {
            uint64_t const out_samples = has_seek ? (seek_end - seek_start)
                                                  : static_cast<uint64_t>(stream_info.samples);
            const uint64_t expected = out_samples *
                                      static_cast<uint64_t>(stream_info.channels) *
                                      static_cast<uint64_t>(stream_info.bps / 8);
            if (!write_wav_header(*out_os, stream_info.sample_rate, stream_info.channels, stream_info.bps,
                                  static_cast<uint32_t>(stream_info.ch_layout), expected)) {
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
        std::span<const uint8_t> cur_audio{};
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

        void run_batch(Decoder &main_dec, std::span<const uint8_t> audio, const StreamInfo &si_base,
                       size_t count, int total_threads) {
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
                        h_ok = (ht.frame_num == static_cast<int>(next_fno) &&
                                ht.sample_rate == orig_sr && ht.channels == orig_ch && ht.bps == orig_bps);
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
                        bool const chains = slot.ok &&
                                            (is_last || k + 1u >= n_cand ||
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
            if (stream_info.sample_rate != orig_sr || stream_info.channels != orig_ch || stream_info.bps != orig_bps) {
                throw std::runtime_error("stream format changed mid-stream");
            }
            main_reader.consume(consumed);

            const auto &decoded_channels = decoder.decoded_channels();
            int const nb_samples = decoded_channels.empty() ? 0 : static_cast<int>(decoded_channels[0].size());
            int const channels = stream_info.channels;

            // Sample window for partial --seek decoding.
            uint64_t const f_sample_start = static_cast<uint64_t>(stream_info.frame_num) *
                                            static_cast<uint64_t>(stream_info.frame_samples);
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
                        pack_channels_to_pcm(restored_channels, slice_count, channels, orig_bps, pcm_buf, slice_start);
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
            std::cerr << "Decode error at frame offset " << main_reader.total_consumed() << ": " << e.what() << "\n";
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
        std::cerr << "Seek decode incomplete: wrote " << total_samples_written
                  << " of " << (seek_end - seek_start) << " requested samples.\n";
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
            if (!to_stdout) {
                file_os.seekp(0);
                if (!write_wav_header(file_os, stream_info.sample_rate, stream_info.channels, stream_info.bps,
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
        if (check_md5 && md.has_md5 &&
            std::memcmp(lossy_md5.digest().data(), md.md5.data(), 16) != 0) {
            std::cerr << "MD5 mismatch on lossy TAK stream: stored " << hex16(md.md5)
                      << ", decoded " << hex16(lossy_md5.digest()) << ".\n";
            return 1;
        }
        if (check_md5 && corr_md.has_md5) {
            err_md5.finalize();
            if (std::memcmp(err_md5.digest().data(), corr_md.md5.data(), 16) != 0) {
                std::cerr << "MD5 mismatch on TAKC residual stream: stored " << hex16(corr_md.md5)
                          << ", decoded " << hex16(err_md5.digest()) << ".\n";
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
            std::cout << "Hybrid lossless restoration verified (TAKC): original MD5 "
                      << hex16(decoded_md5.digest()) << "\n";
        }
    } else if (check_md5 && !has_seek) {
        decoded_md5.finalize();
        std::string const decoded = hex16(decoded_md5.digest());
        if (!md.has_md5) {
            std::cerr << "No MD5 is stored in this stream; it was not verified.\n";
        } else if (std::memcmp(decoded_md5.digest().data(), md.md5.data(), 16) != 0) {
            std::cerr << "MD5 mismatch: stored " << hex16(md.md5) << ", decoded "
                      << decoded << ".\n";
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
            file_os.close();
            if (file_os.fail()) {
                std::cerr << "Failed to write output file.\n";
                return 1; // the guard removes the partial sidecar file
            }

            std::error_code rename_error;
            std::filesystem::rename(temp_path, output_file, rename_error);
            if (rename_error) {
                std::cerr << "Failed to replace output file: " << rename_error.message() << "\n";
                return 1; // the guard removes the sidecar file
            }
            guard.keep();
        }
    }

    if (!quiet) {
        if (test_only) {
            std::cout << "Integrity test passed: " << frames_decoded << " frames, "
                      << total_samples_written << " samples.\n";
        } else {
            std::cout << (use_corr ? "Successfully restored lossless WAV from TAK + TAKC.\n"
                                   : "Successfully decoded TAK file to WAV.\n")
                      << "Decoded " << total_samples_written << " samples.\n";
        }
        std::cout << "Codec config: " << stream_info.sample_rate << "Hz, "
                << stream_info.channels << " channels, "
                << stream_info.bps << " bits per sample.\n";
    }

    return 0;
}

// -v: decode the stream that was just written and compare what comes back with
// the source PCM, so a broken encode is reported here instead of by whoever
// plays the file later.  The two PCM payloads are compared a chunk at a time,
// so verifying a long recording does not need either file in memory.
static int verify_encoded(const std::string &input_file, const std::string &tak_file,
                          bool ignore_header_size, bool check_stored_md5, bool quiet,
                          bool no_correction = true, const std::string &explicit_corr_file = {}) {
    std::string const decoded_file = tak_file + ".verify.wav";
    // Declared before the comparison streams so the decoded file is closed
    // before the guard deletes it (Windows refuses to delete an open file).
    PartialOutputFile cleanup;
    cleanup.track(decoded_file);

    if (do_decode(tak_file, decoded_file, false, check_stored_md5, true,
                  no_correction, explicit_corr_file, !explicit_corr_file.empty()) != 0) {
        std::cerr << "Verification failed: the encoded stream does not decode.\n";
        return 1;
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
            uint64_t const block_align = static_cast<uint64_t>(source_info.channels) *
                                         static_cast<uint64_t>(source_info.bps / 8);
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
            if (static_cast<size_t>(source.gcount()) != take_s ||
                static_cast<size_t>(decoded.gcount()) != take_d) {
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
static int verify_lossy_encoded(const std::string &tak_file, const std::string &expected_md5,
                                bool check_stored_md5, bool quiet) {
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
            std::cerr << "Verification failed: decoded lossy PCM MD5 mismatch: decoded " << got
                      << ", encoded " << expected_md5 << ".\n";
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

static bool configure_preset(const std::string &p, takenc::EncoderConfig &cfg) {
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
        if (suf == 'e') eval = 1;
        else if (suf == 'm') eval = 2;
        else return false;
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

static int do_encode(const std::string &input_file, const std::string &output_file,
                     const takenc::EncoderConfig &cfg, bool quiet) {
    const auto start_time = std::chrono::steady_clock::now();
    bool const from_stdin = (input_file == "-");
    bool const to_stdout = (output_file == "-");

    takenc::EncoderConfig eff_cfg = cfg;
    if (from_stdin) {
        set_binary_mode(stdin);
    }
    if (to_stdout) {
        set_binary_mode(stdout);
        quiet = true;
    }

    double wav_sample_rate = 44100.0;
    if (!quiet && !from_stdin) {
        try {
            std::ifstream probe(input_file, std::ios::binary);
            if (probe) {
                takenc::WavInfo const wi =
                    takenc::read_wav_header(probe, eff_cfg.ignore_header_size, eff_cfg.lossy_quality >= 0);
                if (wi.sample_rate > 0) wav_sample_rate = static_cast<double>(wi.sample_rate);
            }
        } catch (...) {
            // Let encoder report any WAV header errors cleanly.
        }
    }

    takenc::ProgressCallback progress = nullptr;

    if (!quiet) {
        progress = [&, wav_sample_rate](const int64_t processed, const int64_t total) {
            if (total == 0) return;
            const double pct = static_cast<double>(processed) * 100.0 / static_cast<double>(total);

            auto const now = std::chrono::steady_clock::now();
            std::chrono::duration<double> const elapsed = now - start_time;
            double speed = 0.0;
            if (elapsed.count() > 0.0) {
                double const audio_time = static_cast<double>(processed) / wav_sample_rate;
                speed = audio_time / elapsed.count();
            }

            std::cout << "\rProgress: " << std::fixed << std::setprecision(1) << std::setw(5) << pct << " % ";
            if (speed > 0.0) {
                std::cout << "(speed: " << std::fixed << std::setprecision(2) << std::setw(5) << speed << "x)";
            }
            std::cout << std::flush;
        };
    }

    std::string const corr_path =
        eff_cfg.write_correction
            ? (eff_cfg.correction_file.empty() ? (output_file + "c") : eff_cfg.correction_file)
            : std::string();

    try {
        takenc::EncodeResult result;
        if (!from_stdin && !to_stdout) {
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
            std::ofstream file_out;
            std::ofstream corr_out;
            std::ostream *out_ptr = &std::cout;
            std::ostream *corr_ptr = nullptr;

            if (!to_stdout) {
                file_out.open(output_file, std::ios::binary);
                if (!file_out) throw std::runtime_error("Could not open TAK file for writing");
                out_guard.track(output_file);
                out_ptr = &file_out;
            }
            if (eff_cfg.write_correction) {
                if (corr_path.empty() || corr_path == "-") {
                    throw std::runtime_error("Specify -c=<path> when writing a hybrid .takc correction file");
                }
                if (!to_stdout && corr_path == output_file) {
                    throw std::runtime_error("Hybrid correction file path cannot equal the main TAK output path");
                }
                corr_out.open(corr_path, std::ios::binary);
                if (!corr_out) throw std::runtime_error("Could not open TAKC correction file for writing");
                corr_guard.track(corr_path);
                corr_ptr = &corr_out;
            }

            result = takenc::Encoder::encode_stream(*in_ptr, *out_ptr, eff_cfg, progress, corr_ptr);
            out_guard.keep();
            corr_guard.keep();
        }

        if (!quiet) {
            if (result.lossy) {
                std::cout << "\n\nPsychoacoustic lossy (-lossy" << eff_cfg.lossy_quality << "): avg shift "
                          << std::fixed << std::setprecision(2) << result.avg_shift_bits
                          << " bits/sample, RMS SNR " << std::setprecision(1) << result.snr_db << " dB";
                if (eff_cfg.write_md5 || result.has_correction) std::cout << "\nLossy MD5: " << result.md5 << "\n";
                else std::cout << "\n";
                if (result.has_correction) {
                    std::cout << "Hybrid correction (.takc): " << corr_path
                              << "\nOriginal lossless MD5: " << result.orig_md5
                              << "\nExact WAV reconstruction: "
                              << (result.exact_file_reconstructible ? "guaranteed" : "PCM only") << "\n";
                }
            } else {
                if (eff_cfg.write_md5) std::cout << "\n\nMD5: " << result.md5 << "\n";
                else std::cout << "\n\n";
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
                    vrc = verify_encoded(input_file, output_file, eff_cfg.ignore_header_size, true, quiet,
                                         false, corr_path);
                }
            } else if (eff_cfg.lossy_quality >= 0) {
                vrc = verify_lossy_encoded(output_file, result.md5, eff_cfg.write_md5, quiet);
            } else {
                vrc = verify_encoded(input_file, output_file, eff_cfg.ignore_header_size, eff_cfg.write_md5, quiet, true);
            }
            if (vrc != 0) {
                std::cerr << "The output file was written but is not trusted.\n";
                return 1;
            }
        }
    } catch (const std::exception &e) {
        std::cerr << "\nError: " << e.what() << "\n";
        return 1;
    }

    return 0;
}

static bool has_takx_ext(const std::string &path) {
    if (path.size() < 5) return false;
    std::string ext = path.substr(path.size() - 5);
    for (char &c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext == ".takx";
}

namespace {
class PrefixedStreambuf final : public std::streambuf {
public:
    PrefixedStreambuf(std::streambuf *orig, const char *prefix, size_t len) noexcept
        : orig_(orig), len_(len) {
        if (len > 0) std::memcpy(buf_.data(), prefix, len);
    }

protected:
    int_type underflow() override {
        if (pos_ < len_) {
            return traits_type::to_int_type(buf_[pos_]);
        }
        return orig_ != nullptr ? orig_->sgetc() : traits_type::eof();
    }

    int_type uflow() override {
        if (pos_ < len_) {
            return traits_type::to_int_type(buf_[pos_++]);
        }
        return orig_ != nullptr ? orig_->sbumpc() : traits_type::eof();
    }

    std::streamsize xsgetn(char *s, std::streamsize count) override {
        if (count <= 0) return 0;
        std::streamsize total = 0;
        if (pos_ < len_) {
            size_t const take = std::min<size_t>(len_ - pos_, static_cast<size_t>(count));
            std::memcpy(s, buf_.data() + pos_, take);
            pos_ += take;
            s += take;
            count -= static_cast<std::streamsize>(take);
            total += static_cast<std::streamsize>(take);
        }
        if (count > 0 && orig_ != nullptr) {
            total += orig_->sgetn(s, count);
        }
        return total;
    }

private:
    std::streambuf *orig_ = nullptr;
    std::array<char, 64> buf_{};
    size_t pos_ = 0;
    size_t len_ = 0;
};

struct CinRdbufGuard {
    std::streambuf *saved = nullptr;
    explicit CinRdbufGuard(std::streambuf *replacement) noexcept : saved(std::cin.rdbuf(replacement)) {}
    ~CinRdbufGuard() {
        if (saved != nullptr) std::cin.rdbuf(saved);
    }
    CinRdbufGuard(const CinRdbufGuard &) = delete;
    CinRdbufGuard &operator=(const CinRdbufGuard &) = delete;
};
} // namespace

static std::string takx_hex16(const std::array<uint8_t, 16> &digest) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string s(32, '0');
    for (size_t i = 0; i < 16; ++i) {
        s[2 * i] = kHex[(digest[i] >> 4) & 0xFu];
        s[2 * i + 1] = kHex[digest[i] & 0xFu];
    }
    return s;
}

static int do_takx_file_info(const std::string &input_file, bool no_correction, const std::string &explicit_corr) {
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
        std::cout << "Format:               TAK-X " << takx::kFormatVersionString
                  << " (TKX2 container v" << static_cast<int>(info.version) << ")\n"
                  << "Mode:                 "
                  << (info.is_lossy
                          ? (has_corr ? ("Hybrid Lossless (-lossy" + std::to_string(info.lossy_quality) + " + .takxc)")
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
                  << "Wave metadata:        " << (info.has_wave_meta ? "Yes" : "No")
                  << " (exact WAV/RF64: " << ((info.exact_file_reconstructible || has_corr) ? "guaranteed" : "PCM only") << ")\n";
        if (fsize > 0) {
            std::cout << "File size:            " << fsize << " bytes (" << std::fixed << std::setprecision(2)
                      << pct << " % of raw PCM)\n";
            if (has_corr) {
                double const tot_pct = pcm_bytes > 0
                                           ? (100.0 * static_cast<double>(fsize + csize) / static_cast<double>(pcm_bytes))
                                           : 0.0;
                std::cout << "Correction (.takxc):  " << csize << " bytes (total hybrid: "
                          << (fsize + csize) << " bytes, " << std::fixed << std::setprecision(2) << tot_pct << " %)\n";
            }
        }
        if (info.has_md5) {
            std::cout << "PCM MD5:              " << takx_hex16(info.md5) << "\n";
        }
        if (!info.tags.empty()) {
            std::cout << "Tags:                 " << info.tags.size() << " item(s)\n";
            for (const auto &[k, v] : info.tags) {
                std::cout << "  " << k << " = " << v << "\n";
            }
        }
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}

static int do_takx_encode(const std::string &input_file, const std::string &output_file,
                          const takenc::EncoderConfig &cfg,
                          bool no_pitch, bool no_sparse, bool no_nlms, bool no_adaptive, bool quiet) {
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
        takx::TakxEncodeResult res;
        if (from_stdin || to_stdout) {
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
                ofs.open(output_file, std::ios::binary | std::ios::trunc);
                if (!ofs) throw std::runtime_error("cannot create output file: " + output_file);
                out_ptr = &ofs;
            }
            if (xcfg.lossy_quality >= 0 && xcfg.write_correction) {
                if (corr_path.empty() || corr_path == "-") {
                    throw std::runtime_error("Specify -c=<path> when writing a hybrid .takxc correction file with stdout");
                }
                corr_ofs.open(corr_path, std::ios::binary | std::ios::trunc);
                if (!corr_ofs) throw std::runtime_error("cannot create .takxc correction file: " + corr_path);
                corr_ptr = &corr_ofs;
            }
            res = takx::TakxCodec::encode_stream(*in_ptr, *out_ptr, xcfg, fsize, corr_ptr);
        } else {
            res = takx::TakxCodec::encode_file(input_file, output_file, xcfg);
        }
        auto const t1 = std::chrono::steady_clock::now();
        double const sec = std::chrono::duration<double>(t1 - t0).count();

        if (!quiet) {
            double const ratio = res.input_pcm_bytes > 0
                                     ? (100.0 * static_cast<double>(res.output_bytes) /
                                        static_cast<double>(res.input_pcm_bytes))
                                     : 0.0;
            std::cout << "TAK-X encoded: " << res.output_bytes << " bytes ("
                      << std::fixed << std::setprecision(2) << ratio << " % of PCM) in "
                      << std::setprecision(3) << sec << " s\n"
                      << "  Frames: " << res.total_frames
                      << " | Avg decode MACs/sample: " << std::setprecision(1) << res.avg_decode_macs
                      << " | NLMS ch: " << res.nlms_channels
                      << " | LTP pitch sf: " << res.pitch_subframes
                      << " | Sparse sf: " << res.sparse_subframes
                      << " | Delay-FIR fr: " << res.delay_fir_frames << "\n";
            if (res.lossy) {
                std::cout << "  Psychoacoustic (-lossy" << xcfg.lossy_quality << "): avg shift "
                          << std::setprecision(2) << res.avg_shift_bits << " b/s, SNR "
                          << std::setprecision(1) << res.snr_db << " dB | Lossy MD5: " << takx_hex16(res.md5) << "\n";
                if (res.has_correction) {
                    std::cout << "  Hybrid correction (.takxc): " << corr_path << " (" << res.correction_bytes
                              << " B) | Lossless MD5: " << takx_hex16(res.orig_md5) << "\n";
                }
            } else {
                std::cout << "  PCM MD5: " << takx_hex16(res.md5)
                          << " | Exact WAV/RF64: " << (res.exact_file_reconstructible ? "guaranteed" : "PCM only") << "\n";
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
            takx::TakxCodec::decode_file(output_file, {}, vopts);
            if (!quiet) std::cout << "Verification OK (CRC-32 + MD5 verified).\n";
        }
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}

static int do_takx_decode(const std::string &input_file, const std::string &output_file,
                          bool test_only, bool check_md5, bool quiet,
                          bool no_correction, const std::string &explicit_corr_file,
                          bool require_correction, int threads, const std::string &seek_spec) {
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
        opts.verify_md5 = check_md5 || test_only;
        opts.restore_wave_meta = seek_spec.empty();
        opts.threads = threads;
        opts.ignore_correction = no_correction;
        opts.require_correction = require_correction;
        opts.correction_file = explicit_corr_file;

        if (!seek_spec.empty()) {
            if (from_stdin) {
                std::cerr << "Error: --seek requires a seekable .takx file input.\n";
                return 1;
            }
            takx::TakxStreamInfo info = takx::TakxCodec::inspect_file(input_file);
            uint64_t s_start = 0, s_end = 0;
            if (!parse_seek_range(seek_spec, static_cast<int>(info.sample_rate), info.total_samples, s_start, s_end)) {
                std::cerr << "Error: invalid --seek range '" << seek_spec << "'.\n";
                return 1;
            }
            opts.has_range = true;
            opts.start_sample = s_start;
            opts.has_end_sample = true;
            opts.end_sample = s_end;
            opts.verify_md5 = false;
        }

        auto const t0 = std::chrono::steady_clock::now();
        takx::TakxDecodeResult res;
        if (from_stdin || to_stdout) {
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
                ofs.open(output_file, std::ios::binary | std::ios::trunc);
                if (!ofs) throw std::runtime_error("cannot create output file: " + output_file);
                out_ptr = &ofs;
            }
            if (!no_correction) {
                std::string const cand = !explicit_corr_file.empty()
                                             ? explicit_corr_file
                                             : (!from_stdin ? (input_file + "c") : std::string{});
                if (!cand.empty()) {
                    corr_ifs.open(cand, std::ios::binary);
                    if (corr_ifs) corr_ptr = &corr_ifs;
                    else if (require_correction || !explicit_corr_file.empty()) {
                        throw std::runtime_error("TAK-X: required .takxc correction file not found: " + cand);
                    }
                } else if (require_correction) {
                    throw std::runtime_error("TAK-X: specify -c=<path> when decoding hybrid .takx from stdin");
                }
            }
            res = takx::TakxCodec::decode_stream(*in_ptr, out_ptr, opts, corr_ptr);
        } else {
            res = takx::TakxCodec::decode_file(input_file, output_file, opts);
        }
        auto const t1 = std::chrono::steady_clock::now();
        double const sec = std::chrono::duration<double>(t1 - t0).count();

        if (!quiet) {
            std::cout << (test_only ? "TAK-X test OK: " : "TAK-X decoded: ")
                      << res.decoded_samples << " samples (" << res.decoded_frames << " frames) in "
                      << std::fixed << std::setprecision(3) << sec << " s";
            if (res.used_correction) std::cout << " [Hybrid .takxc lossless restored]";
            if (res.md5_verified) std::cout << " [CRC-32 + MD5 OK]";
            std::cout << "\n";
        }
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}

static std::map<std::string, std::string> extract_tak_ape_tags(const std::string &tak_path) {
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

static bool tak_file_has_wave_meta(const std::string &tak_path) {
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

static void merge_extracted_tags(std::map<std::string, std::string> &dst_cli_tags,
                                 const std::map<std::string, std::string> &src_tags) {
    auto ieq = [](const std::string &a, const std::string &b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(a[i])) !=
                std::tolower(static_cast<unsigned char>(b[i]))) return false;
        }
        return true;
    };
    for (const auto &[k, v] : src_tags) {
        bool exists = false;
        for (const auto &[dk, dv] : dst_cli_tags) {
            (void)dv;
            if (ieq(dk, k)) { exists = true; break; }
        }
        if (!exists) dst_cli_tags[k] = v;
    }
}

static void print_help(const char *prog_name) {
    std::cout << "TAKX Audio Codec " << takx::kVersionString
              << " (TAKC 2.3.3 Compat + TAK-X " << takx::kFormatVersionString << " & Multi-Format Transcoder)\n"
            << "\n"
            << "Usage: " << prog_name << " [options] <input|-> [output|-]\n"
            << "\n"
            << "Core Mode & Codec Options:\n"
            << "  -e                Encode mode (default for WAV/FLAC/WV/ALAC/MP3/Opus/AIFF/W64/CAF/AU/QOA/etc.)\n"
            << "  -d                Decode mode (default for .tak/.takx; auto-restores via adjacent .takc/.takxc)\n"
            << "                    Note: .tak <-> .takx cross-codec transcoding runs automatically when specified!\n"
            << "  -t                Test mode: decode and verify, write no audio\n"
            << "  -tak, --tak, --compat, --format=tak   Use original TAK 2.3.3 compatible format (.tak / .takc)\n"
            << "  -x, -takx, --takx, --format=takx      Use TAK-X " << takx::kFormatVersionString
            << " (.takx / .takxc): bit-exact 8/16/24/32-bit int\n"
            << "                    & 32/64-bit IEEE float, 1..32 ch, 1..768 kHz, companded PARCOR + AVX2 NLMS + LTP + OMP,\n"
            << "                    3-step stereo lifting, causal/cross-channel 8-ctx rANS, parallel decode, 64-bit seek\n"
            << "  --no-pitch / --no-sparse / --no-nlms / --no-adaptive-frames   Disable individual TAK-X stages\n"
            << "\n"
            << "Multi-Format Lossless & Lossy Codec Options:\n"
            << "  --formats         List all supported lossless and lossy audio formats & containers\n"
            << "  -f=FMT, --out-format=FMT   Explicit output format (wav, rf64, w64, aiff, aifc, caf, au, raw,\n"
            << "                             flac, wv, alac, m4a, tta, qoa, mp3, opus, ogg, aac, ac3, eac3, mp2, wma, ulaw, alaw)\n"
            << "  --in-format=FMT            Explicit input format hint (useful for stdin '-' or extensionless files)\n"
            << "  -oc=CODEC, --out-codec=C   Explicit output sub-codec (e.g. aac or alac for .m4a; ulaw/alaw/adpcm for .wav)\n"
            << "  -b=RATE, --bitrate=RATE    Target lossy output bitrate (e.g. 128k, 192k, 256k, 320k)\n"
            << "  -V=Q, --vbr=Q              Target lossy VBR quality (0..9 for MP3 LAME, 0..10 for Vorbis)\n"
            << "  --raw=SR:CH:FMT            Headerless raw PCM/float spec (e.g. 44100:2:s16le, 48000:2:f32be)\n"
            << "  --pcm-bits=N               Convert decoded/encoded integer PCM width (8, 16, 24, or 32)\n"
            << "  --backend=MODE             Transcode backend: auto (default: built-in native first, FFmpeg fallback),\n"
            << "                             native (100% built-in C++20 only), or ffmpeg\n"
            << "  --no-tags                  Do not copy metadata tags across formats\n"
            << "\n"
            << "Compression, Verification & Archival Options:\n"
            << "  -md5              Encode: store and print the PCM MD5. Decode: verify stored MD5\n"
            << "  -overwrite        Silently overwrite destination file(s)\n"
            << "  -q, -silent       Suppress progress output\n"
            << "  -p#               Compression preset (0-4 with optional e/m, -pMax, or -p5; default -p2)\n"
            << "  -lossy[#]         Optional psychoacoustic lossy mode (0=Compact .. 5=Audiophile, default 3)\n"
            << "                    Supported in both TAK 2.3.3 (.tak) and TAK-X (.takx); off (lossless) unless specified\n"
            << "  -c[=path]         Hybrid mode: with -lossy, write .takc/.takxc correction file for bit-exact\n"
            << "                    lossless restoration; on decode/test/fi, require or specify correction file\n"
            << "  -noc              Ignore adjacent .takc/.takxc correction file on decode/test/fi (standalone lossy)\n"
            << "  -st[=N]           Write CRC-24 SeekTable (0x02) + 2s periodic frame info (every N frames, def 4)\n"
            << "  --seek=S[:E]      Sample-accurate seek decode (samples, or seconds with 's' suffix, e.g. 1.5s:3s)\n"
            << "  -ex, --exhaustive-entropy  Use globally exhaustive entropy-mode DP search (1..max_lpc_mode)\n"
            << "  --max-entropy-mode=M       Limit maximum entropy mode index (1..50, default 50)\n"
            << "  -dcl=W, --decode-cost=W    Decoder-complexity penalty weight (bits per tap per 1024 samples)\n"
            << "  --max-decode-taps=N        Hard ceiling on predictor order (4..256)\n"
            << "  --strict-archival          Fail encode if whole-file byte-identical WAV recovery cannot be guaranteed\n"
            << "  -fsl#             Frame size limit (512, 1024, 2048, 4096, 8192, 16384)\n"
            << "  -wm#              Wave metadata: 0=disable, 1=default (1 MiB), 46..1048576=max bytes\n"
            << "  -tt k=v           Add metadata tag item (APEv2 for .tak, native CRC-32 TagMeta for .takx)\n"
            << "  -tn#              Number of threads (0/Auto/Max = auto [default], 1..256; also parallelizes TAK-X decode)\n"
            << "  -ihs              Ignore header size (for streaming unknown lengths)\n"
            << "  -v                Verify the encode: decode it and compare the PCM\n"
            << "  -fi               Show file information for a .tak/.takx (and adjacent .takc/.takxc) without decoding\n"
            << "  -version          Print the program version\n"
            << "\n"
            << "Use '-' as input or output for binary stdin/stdout piping (specify -e, -d, -t, or -fi).\n\n";
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_help(argv[0]);
        return EXIT_FAILURE;
    }

    takenc::EncoderConfig cfg;
    configure_preset("2", cfg); // default -p2
    takio::TranscodeOptions topts;
    std::string input_file;
    std::string output_file;
    std::string explicit_corr_file;
    std::string seek_spec;
    bool force_encode = false;
    bool force_decode = false;
    bool test_only = false;
    bool check_md5 = false;
    bool quiet = false;
    bool want_file_info = false;
    bool no_correction = false;
    bool require_correction = false;
    bool force_tak = false;
    bool force_takx = false;
    bool takx_no_pitch = false;
    bool takx_no_sparse = false;
    bool takx_no_nlms = false;
    bool takx_no_adaptive = false;

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "-e") {
            force_encode = true;
        } else if (arg == "-d") {
            force_decode = true;
        } else if (arg == "-t") {
            test_only = true;
            force_decode = true;
        } else if (arg == "--formats" || arg == "-formats") {
            takio::print_supported_formats(std::cout);
            return EXIT_SUCCESS;
        } else if (arg == "-tak" || arg == "--tak" || arg == "--compat" || arg == "--format=tak") {
            force_tak = true;
        } else if (arg == "-x" || arg == "-takx" || arg == "--takx" || arg == "--format=takx") {
            force_takx = true;
        } else if (arg.starts_with("--format=") || arg.starts_with("-f=") || arg.starts_with("--out-format=")) {
            std::string const val = arg.starts_with("--out-format=")
                                        ? arg.substr(13)
                                        : (arg.starts_with("--format=") ? arg.substr(9) : arg.substr(3));
            takio::AudioFormat const af = takio::parse_format_name(val);
            if (af == takio::AudioFormat::Tak) {
                force_tak = true;
                topts.out_format_hint = "tak";
            } else if (af == takio::AudioFormat::Takx) {
                force_takx = true;
                topts.out_format_hint = "takx";
            } else if (af != takio::AudioFormat::Unknown) {
                topts.out_format_hint = val;
            } else {
                std::cerr << "Error: unknown audio format '" << val << "' (run --formats to list supported formats).\n";
                return 1;
            }
        } else if (arg.starts_with("--in-format=")) {
            std::string const val = arg.substr(12);
            if (takio::parse_format_name(val) == takio::AudioFormat::Unknown) {
                std::cerr << "Error: unknown input audio format '" << val << "' (run --formats to list supported formats).\n";
                return 1;
            }
            topts.in_format_hint = val;
        } else if (arg.starts_with("-oc=") || arg.starts_with("--out-codec=")) {
            topts.out_codec = arg.starts_with("-oc=") ? arg.substr(4) : arg.substr(12);
            if (topts.out_codec.empty()) {
                std::cerr << "Error: --out-codec requires a codec name.\n";
                return 1;
            }
        } else if (arg.starts_with("-b=") || arg.starts_with("--bitrate=")) {
            topts.bitrate = arg.starts_with("-b=") ? arg.substr(3) : arg.substr(10);
            if (topts.bitrate.empty()) {
                std::cerr << "Error: --bitrate requires a bitrate value (e.g. 192k).\n";
                return 1;
            }
        } else if (arg.starts_with("-V=") || arg.starts_with("--vbr=")) {
            std::string const val = arg.starts_with("-V=") ? arg.substr(3) : arg.substr(6);
            int qv = 0;
            if (!parse_flag_int(val, 0, 10, qv)) {
                std::cerr << "Error: invalid VBR quality '" << val << "' (0..10).\n";
                return 1;
            }
            topts.vbr_quality = qv;
        } else if (arg.starts_with("--raw=")) {
            std::string rerr;
            if (!takio::parse_raw_spec(arg.substr(6), topts.raw_spec, rerr)) {
                std::cerr << "Error: " << rerr << "\n";
                return 1;
            }
        } else if (arg.starts_with("--pcm-bits=")) {
            int pb = 0;
            if (!parse_flag_int(arg.substr(11), 8, 32, pb) || (pb != 8 && pb != 16 && pb != 24 && pb != 32)) {
                std::cerr << "Error: invalid --pcm-bits '" << arg.substr(11) << "' (expected 8, 16, 24, or 32).\n";
                return 1;
            }
            topts.target_pcm_bits = pb;
        } else if (arg.starts_with("--backend=")) {
            std::string bval = arg.substr(10);
            for (char &c : bval) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (bval == "auto") topts.backend = takio::BackendPref::Auto;
            else if (bval == "native") topts.backend = takio::BackendPref::Native;
            else if (bval == "ffmpeg") topts.backend = takio::BackendPref::FFmpeg;
            else {
                std::cerr << "Error: invalid --backend '" << arg.substr(10) << "' (expected auto, native, or ffmpeg).\n";
                return 1;
            }
        } else if (arg == "--no-tags") {
            topts.copy_tags = false;
        } else if (arg == "--no-pitch") {
            takx_no_pitch = true;
        } else if (arg == "--no-sparse") {
            takx_no_sparse = true;
        } else if (arg == "--no-nlms") {
            takx_no_nlms = true;
        } else if (arg == "--no-adaptive-frames") {
            takx_no_adaptive = true;
        } else if (arg == "-h" || arg == "--help") {
            print_help(argv[0]);
            return EXIT_SUCCESS;
        } else if (arg == "-version" || arg == "--version") {
            print_version();
            return EXIT_SUCCESS;
        } else if (arg.starts_with("-fi")) {
            // -fi, -fi# and -fim#; the mode digit is accepted for reference
            // compatibility, this build has a single report format.
            std::string const mode = arg.starts_with("-fim") ? arg.substr(4) : arg.substr(3);
            if (!mode.empty() && (mode.size() != 1 || mode[0] < '0' || mode[0] > '5')) {
                std::cerr << "Error: invalid file information mode '" << mode << "' (0-5).\n";
                return 1;
            }
            want_file_info = true;
        } else if (arg.starts_with("-p")) {
            std::string const p = arg.substr(2);
            if (!configure_preset(p, cfg)) {
                std::cerr << "Error: invalid preset '" << p << "' (0-4 with optional e/m, Max, or 5).\n";
                return 1;
            }
        } else if (arg == "-lossy") {
            cfg.lossy_quality = 3; // Transparent default
        } else if (arg.starts_with("-lossy")) {
            int q = 0;
            if (!parse_flag_int(arg.substr(6), 0, 5, q)) {
                std::cerr << "Error: invalid lossy quality '" << arg.substr(6) << "' (0 to 5).\n";
                return 1;
            }
            cfg.lossy_quality = q;
        } else if (arg == "-c") {
            cfg.write_correction = true;
            require_correction = true;
        } else if (arg.starts_with("-c=")) {
            std::string const path = arg.substr(3);
            if (path.empty()) {
                std::cerr << "Error: -c= requires a file path.\n";
                return 1;
            }
            cfg.write_correction = true;
            cfg.correction_file = path;
            explicit_corr_file = path;
            require_correction = true;
        } else if (arg == "-noc" || arg == "--no-correction") {
            no_correction = true;
        } else if (arg == "-st" || arg == "--seek-table") {
            cfg.write_seek_table = true;
        } else if (arg.starts_with("-st=") || arg.starts_with("--seek-table=")) {
            std::string const val = arg.starts_with("-st=") ? arg.substr(4) : arg.substr(13);
            int iv = 4;
            if (!parse_flag_int(val, 1, 65535, iv)) {
                std::cerr << "Error: invalid seek interval '" << val << "' (1..65535 frames).\n";
                return 1;
            }
            cfg.write_seek_table = true;
            cfg.seek_interval_frames = iv;
        } else if (arg.starts_with("--seek=")) {
            seek_spec = arg.substr(7);
            if (seek_spec.empty()) {
                std::cerr << "Error: --seek= requires a start[:end] specification.\n";
                return 1;
            }
        } else if (arg == "-ex" || arg == "--exhaustive-entropy") {
            cfg.exact_entropy_search = true;
        } else if (arg.starts_with("--max-entropy-mode=")) {
            int mm = 50;
            if (!parse_flag_int(arg.substr(19), 1, 50, mm)) {
                std::cerr << "Error: invalid --max-entropy-mode (1..50).\n";
                return 1;
            }
            cfg.max_lpc_mode = mm;
        } else if (arg.starts_with("-dcl=") || arg.starts_with("--decode-cost=")) {
            std::string const val = arg.starts_with("-dcl=") ? arg.substr(5) : arg.substr(14);
            char *end = nullptr;
            errno = 0;
            double const lam = std::strtod(val.c_str(), &end);
            if (val.empty() || end != val.c_str() + val.size() || errno == ERANGE || !std::isfinite(lam) || lam < 0.0) {
                std::cerr << "Error: invalid decode cost weight '" << val << "' (expected >= 0.0).\n";
                return 1;
            }
            cfg.decode_complexity_lambda = lam;
        } else if (arg.starts_with("--max-decode-taps=")) {
            int taps = 0;
            if (!parse_flag_int(arg.substr(18), 0, 256, taps)) {
                std::cerr << "Error: invalid --max-decode-taps (0..256).\n";
                return 1;
            }
            cfg.max_decode_taps = taps;
        } else if (arg == "--strict-archival") {
            cfg.require_exact_file = true;
        } else if (arg.starts_with("-tn")) {
            std::string const tval = arg.substr(3);
            if (tval == "Max" || tval == "max" || tval == "Auto" || tval == "auto") {
                cfg.threads = 0;
            } else {
                int threads = 0;
                if (!parse_flag_int(tval, 0, 256, threads)) {
                    std::cerr << "Error: invalid thread count '" << tval << "' (0/Auto/Max or 1 to 256).\n";
                    return 1;
                }
                cfg.threads = threads;
            }
        } else if (arg.starts_with("-fsl")) {
            int limit = 0;
            if (!parse_flag_int(arg.substr(4), 0, 16384, limit) ||
                (limit != 0 && limit != 512 && limit != 1024 && limit != 2048 &&
                 limit != 4096 && limit != 8192 && limit != 16384)) {
                std::cerr << "Error: invalid frame size limit '" << arg.substr(4)
                          << "' (512, 1024, 2048, 4096, 8192, or 16384).\n";
                return 1;
            }
            cfg.frame_size_limit = limit;
        } else if (arg.starts_with("-wm")) {
            int wm = 0;
            if (!parse_flag_int(arg.substr(3), 0, 1048576, wm) || (wm > 1 && wm < 46)) {
                std::cerr << "Error: invalid wave metadata mode '" << arg.substr(3)
                          << "' (0, 1, or 46..1048576).\n";
                return 1;
            }
            cfg.wave_metadata_mode = wm;
        } else if (arg == "-tt") {
            if (i + 1 >= argc) {
                std::cerr << "Error: -tt requires a key=value argument.\n";
                return 1;
            }
            std::string const kv = argv[++i];
            size_t const eq = kv.find('=');
            if (eq == std::string::npos || eq == 0) {
                std::cerr << "Error: invalid tag '" << kv << "' (expected key=value).\n";
                return 1;
            }
            cfg.ape_tags[kv.substr(0, eq)] = kv.substr(eq + 1);
        } else if (arg == "-md5") {
            cfg.write_md5 = true;
            check_md5 = true;
        } else if (arg == "-ihs") {
            cfg.ignore_header_size = true;
        } else if (arg == "-v") {
            cfg.verify = true;
        } else if (arg == "-overwrite" || arg == "--overwrite") {
            cfg.overwrite = true;
        } else if (arg == "-silent" || arg == "-q" || arg == "--quiet") {
            cfg.silent = true;
            quiet = true;
        } else if (arg == "-w") {
            cfg.wait_on_exit = true;
        } else if (arg.size() > 1 && arg[0] == '-') {
            std::cerr << "Error: unknown option '" << arg << "'.\n";
            return 1;
        } else {
            if (input_file.empty()) {
                input_file = arg;
            } else if (output_file.empty()) {
                output_file = arg;
            } else {
                std::cerr << "Error: unexpected extra argument '" << arg << "'.\n";
                return 1;
            }
        }
    }

    if (force_tak && force_takx) {
        std::cerr << "Error: -tak/--format=tak and -x/--format=takx are mutually exclusive.\n";
        return 1;
    }

    if (force_encode && force_decode) {
        std::cerr << "Error: -e and -d/-t are mutually exclusive.\n";
        return 1;
    }

    if (require_correction && no_correction) {
        std::cerr << "Error: -c and -noc are mutually exclusive.\n";
        return 1;
    }

    if (input_file.empty()) {
        std::cerr << "Error: No input file specified.\n";
        return 1;
    }

    bool const from_stdin = (input_file == "-");
    if (from_stdin && !want_file_info && !force_encode && !force_decode) {
        std::cerr << "Error: specify -e, -d, -t, or -fi when reading from stdin ('-').\n";
        return 1;
    }

    auto pause_if_requested = [&cfg, from_stdin](bool stdout_piped) {
        if (!cfg.wait_on_exit || from_stdin || stdout_piped) return;
        std::cout << "\nPress Enter to continue...";
        std::cout.flush();
        std::string line;
        std::getline(std::cin, line);
    };

    // Peek up to 36 magic bytes on stdin so TAK/TAKX/WAV/FLAC/Opus/QOA/etc. are detected seamlessly.
    std::unique_ptr<PrefixedStreambuf> stdin_pref_buf;
    std::unique_ptr<CinRdbufGuard> stdin_guard;
    takio::AudioFormat stdin_magic_fmt = takio::AudioFormat::Unknown;
    bool stdin_is_takx = false;
    if (from_stdin && (want_file_info || force_decode || force_encode)) {
        set_binary_mode(stdin);
        char peek36[36]{};
        std::streamsize const got = std::cin.rdbuf()->sgetn(peek36, 36);
        if (got >= 4) {
            if (takx::TakxCodec::is_takx_magic(peek36)) stdin_is_takx = true;
            stdin_magic_fmt = takio::detect_format_from_magic(
                reinterpret_cast<const uint8_t *>(peek36), static_cast<size_t>(got));
        }
        stdin_pref_buf = std::make_unique<PrefixedStreambuf>(
            std::cin.rdbuf(), peek36, static_cast<size_t>(std::max<std::streamsize>(0, got)));
        stdin_guard = std::make_unique<CinRdbufGuard>(stdin_pref_buf.get());
    }

    // Determine effective input format
    takio::AudioFormat in_fmt = takio::AudioFormat::Unknown;
    if (!topts.in_format_hint.empty()) {
        in_fmt = takio::parse_format_name(topts.in_format_hint);
    } else if (from_stdin) {
        in_fmt = stdin_magic_fmt;
        if (in_fmt == takio::AudioFormat::Unknown && topts.raw_spec.valid) {
            in_fmt = takio::AudioFormat::Raw;
        }
    } else {
        in_fmt = takio::detect_format_from_path(input_file);
        // Check header magic if extension is unknown, or if a .tak/.takx file actually holds the other TAK magic
        std::ifstream mprobe(input_file, std::ios::binary);
        if (mprobe) {
            uint8_t mb[36]{};
            mprobe.read(reinterpret_cast<char *>(mb), sizeof(mb));
            auto const mgot = static_cast<size_t>(mprobe.gcount());
            takio::AudioFormat const mfmt = takio::detect_format_from_magic(mb, mgot);
            if (in_fmt == takio::AudioFormat::Unknown) {
                in_fmt = mfmt;
            } else if ((in_fmt == takio::AudioFormat::Tak && mfmt == takio::AudioFormat::Takx) ||
                       (in_fmt == takio::AudioFormat::Takx && mfmt == takio::AudioFormat::Tak)) {
                in_fmt = mfmt;
            }
        }
        if (in_fmt == takio::AudioFormat::Unknown && topts.raw_spec.valid) {
            in_fmt = takio::AudioFormat::Raw;
        }
    }

    if (want_file_info) {
        if (!force_tak && !force_takx && !from_stdin &&
            in_fmt != takio::AudioFormat::Unknown &&
            in_fmt != takio::AudioFormat::Tak &&
            in_fmt != takio::AudioFormat::Takx) {
            int const ret = takio::print_foreign_file_info(input_file, in_fmt, std::cout);
            pause_if_requested(false);
            return ret;
        }
        bool const info_takx = !force_tak &&
                               (force_takx ||
                                (from_stdin ? stdin_is_takx
                                            : (in_fmt == takio::AudioFormat::Takx || has_takx_ext(input_file) ||
                                               takx::TakxCodec::is_takx_file(input_file))));
        int const ret = info_takx ? do_takx_file_info(input_file, no_correction, explicit_corr_file)
                                  : do_file_info(input_file, no_correction, explicit_corr_file);
        pause_if_requested(false);
        return ret;
    }

    takio::AudioFormat const out_ext_fmt = takio::detect_format_from_path(output_file);
    takio::AudioFormat const out_hint_fmt = topts.out_format_hint.empty()
                                                ? takio::AudioFormat::Unknown
                                                : takio::parse_format_name(topts.out_format_hint);

    // Detect direct .tak <-> .takx cross-codec transcoding!
    bool const cross_tak_to_takx =
        !test_only && (in_fmt == takio::AudioFormat::Tak) && !force_tak &&
        (force_takx || out_ext_fmt == takio::AudioFormat::Takx || out_hint_fmt == takio::AudioFormat::Takx);
    bool const cross_takx_to_tak =
        !test_only && (in_fmt == takio::AudioFormat::Takx) && !force_takx &&
        (force_tak || out_ext_fmt == takio::AudioFormat::Tak || out_hint_fmt == takio::AudioFormat::Tak);
    bool const is_cross_tak = cross_tak_to_takx || cross_takx_to_tak;

    // Auto-detect encode vs decode mode if not cross-transcoding
    bool is_encode = true;
    if (is_cross_tak) {
        is_encode = true;
    } else if (force_encode) {
        is_encode = true;
    } else if (force_decode) {
        is_encode = false;
    } else if (in_fmt == takio::AudioFormat::Tak || in_fmt == takio::AudioFormat::Takx) {
        is_encode = false;
    }

    bool const use_takx = is_cross_tak
                              ? cross_tak_to_takx
                              : (!force_tak &&
                                 (force_takx ||
                                  (is_encode
                                       ? (has_takx_ext(output_file) || out_hint_fmt == takio::AudioFormat::Takx)
                                       : (from_stdin ? stdin_is_takx
                                                     : (in_fmt == takio::AudioFormat::Takx || has_takx_ext(input_file) ||
                                                        takx::TakxCodec::is_takx_file(input_file))))));

    if (is_encode && !is_cross_tak && cfg.write_correction && cfg.lossy_quality < 0) {
        std::cerr << "Error: hybrid correction (-c) requires -lossy mode.\n";
        return 1;
    }

    if (!test_only && output_file.empty()) {
        if (from_stdin) {
            if (is_encode) {
                std::cerr << "Error: specify an output file path when encoding from stdin ('-').\n";
                return 1;
            }
            output_file = "-";
        } else {
            std::string def_ext = is_encode ? (use_takx ? ".takx" : ".tak") : ".wav";
            if (!is_encode && out_hint_fmt != takio::AudioFormat::Unknown) {
                std::string const hext = takio::default_extension_for_format(out_hint_fmt);
                if (!hext.empty()) def_ext = hext;
            }
            size_t const dot = input_file.find_last_of('.');
            size_t const sep = input_file.find_last_of("/\\");
            if (dot != std::string::npos && (sep == std::string::npos || dot > sep)) {
                output_file = input_file.substr(0, dot) + def_ext;
            } else {
                output_file = input_file + def_ext;
            }
        }
    }

    bool const to_stdout = (!test_only && output_file == "-");
    if (to_stdout) {
        quiet = true;
        cfg.silent = true;
    }

    if (is_encode && cfg.verify && (from_stdin || to_stdout)) {
        std::cerr << "Error: -v verification cannot be used with stdin/stdout pipes ('-').\n";
        return 1;
    }

    bool const enc_writes_corr = is_encode && cfg.write_correction && cfg.lossy_quality >= 0;
    if (enc_writes_corr && to_stdout && cfg.correction_file.empty()) {
        std::cerr << "Error: specify -c=<path> when encoding to stdout ('-') with a correction file.\n";
        return 1;
    }

    if (!test_only && !to_stdout && !cfg.overwrite) {
        auto check_overwrite = [&](const std::string &path) -> int {
            std::ifstream f(path);
            if (!f.good()) return 1; // ok to write
            if (from_stdin) {
                std::cerr << "Error: file '" << path << "' already exists; pass -overwrite when reading from stdin.\n";
                return -1;
            }
            std::cout << "File '" << path << "' already exists. Overwrite? (y/n): ";
            std::string ans;
            std::getline(std::cin, ans);
            if (ans != "y" && ans != "Y") return 0;
            return 1;
        };
        int const oc1 = check_overwrite(output_file);
        if (oc1 <= 0) return oc1 < 0 ? 1 : 0;
        if (enc_writes_corr) {
            std::string const cpath = cfg.correction_file.empty() ? (output_file + "c") : cfg.correction_file;
            int const oc2 = check_overwrite(cpath);
            if (oc2 <= 0) return oc2 < 0 ? 1 : 0;
        }
    }

    if (!quiet) {
        std::cout << (use_takx ? "TAK-X Audio Codec " TAKX_VERSION_STRING "\n\n"
                               : "TAK Audio Compressor/Decompressor 2.3.3\n\n");
        if (test_only) {
            std::cout << "Testing: " << input_file << "\n";
        } else if (is_cross_tak) {
            std::cout << "Transcoding: " << input_file << " -> " << output_file << "\n";
        } else {
            std::cout << (is_encode ? "Encoding: " : "Decoding: ") << input_file
                      << " -> " << output_file << "\n";
        }
    }

    topts.preset = cfg.preset;
    topts.target_is_tak233 = !use_takx;
    topts.target_is_lossy_tak = (cfg.lossy_quality >= 0);

    int ret = 0;
    try {
        if (is_cross_tak) {
            // Direct .tak <-> .takx cross-codec transcoding with tag & WaveMeta preservation
            takio::TempWavGuard mid_wav;
            mid_wav.path = takio::make_unique_temp_path("_xtak.wav");
            takenc::EncoderConfig eff_cfg = cfg;
            if (cfg.lossy_quality < 0) {
                eff_cfg.write_correction = false;
                eff_cfg.correction_file.clear();
            }
            bool const dec_req_corr = (cfg.lossy_quality < 0) ? require_correction : false;
            std::string const dec_corr_file = (cfg.lossy_quality < 0) ? explicit_corr_file : std::string{};

            if (cross_tak_to_takx) {
                bool had_wave_meta = false;
                if (!from_stdin) {
                    had_wave_meta = tak_file_has_wave_meta(input_file);
                    if (topts.copy_tags) {
                        merge_extracted_tags(eff_cfg.ape_tags, extract_tak_ape_tags(input_file));
                    }
                }
                int const drc = do_decode(input_file, mid_wav.path, false, true, true,
                                          no_correction, dec_corr_file, dec_req_corr, seek_spec, cfg.threads);
                if (drc != 0) return drc;
                if (!had_wave_meta && !eff_cfg.require_exact_file) {
                    eff_cfg.wave_metadata_mode = 0;
                }
                std::string enc_in = mid_wav.path;
                takio::TempWavGuard conv_wav;
                if (topts.target_pcm_bits != 0) {
                    bool is_orig = false;
                    std::map<std::string, std::string> dummy_tags;
                    takio::decode_foreign_to_wav(mid_wav.path, topts, conv_wav, enc_in, is_orig, dummy_tags);
                    eff_cfg.wave_metadata_mode = 0;
                }
                ret = do_takx_encode(enc_in, output_file, eff_cfg, takx_no_pitch, takx_no_sparse,
                                     takx_no_nlms, takx_no_adaptive, quiet);
            } else {
                bool had_wave_meta = false;
                bool src_f64 = false;
                if (!from_stdin) {
                    takx::TakxStreamInfo const xinfo = takx::TakxCodec::inspect_file(input_file);
                    had_wave_meta = xinfo.exact_file_reconstructible;
                    src_f64 = (xinfo.format == takx::SampleFormat::Float64);
                    if (topts.copy_tags) {
                        merge_extracted_tags(eff_cfg.ape_tags, xinfo.tags);
                    }
                    if (xinfo.channels > 16u || xinfo.sample_rate < 8000u || xinfo.sample_rate > 192000u) {
                        throw std::runtime_error(
                            "TAK 2.3.3 supports 1..16 channels and 8000..192000 Hz; source TAK-X stream exceeds TAK 2.3.3 limits");
                    }
                    if (topts.target_pcm_bits == 0 && eff_cfg.lossy_quality < 0 &&
                        (xinfo.format == takx::SampleFormat::Int32 ||
                         xinfo.format == takx::SampleFormat::Float32 ||
                         xinfo.format == takx::SampleFormat::Float64)) {
                        throw std::runtime_error(
                            "TAK-X source uses 32/64-bit precision, while TAK 2.3.3 lossless supports 8/16/24-bit integer PCM; "
                            "specify --pcm-bits=24 or -lossy");
                    }
                }
                int const drc = do_takx_decode(input_file, mid_wav.path, false, true, true,
                                               no_correction, dec_corr_file, dec_req_corr,
                                               cfg.threads, seek_spec);
                if (drc != 0) return drc;
                if (!had_wave_meta && !eff_cfg.require_exact_file) {
                    eff_cfg.wave_metadata_mode = 0;
                }
                std::string enc_in = mid_wav.path;
                takio::TempWavGuard conv_wav;
                if (topts.target_pcm_bits != 0 || (src_f64 && eff_cfg.lossy_quality >= 0)) {
                    bool is_orig = false;
                    std::map<std::string, std::string> dummy_tags;
                    takio::decode_foreign_to_wav(mid_wav.path, topts, conv_wav, enc_in, is_orig, dummy_tags);
                    eff_cfg.wave_metadata_mode = 0;
                }
                ret = do_encode(enc_in, output_file, eff_cfg, quiet);
            }
        } else if (is_encode) {
            bool const direct_stdin_wav =
                from_stdin && topts.in_format_hint.empty() && !topts.raw_spec.valid && topts.target_pcm_bits == 0 &&
                (in_fmt == takio::AudioFormat::Wav || in_fmt == takio::AudioFormat::Rf64 ||
                 in_fmt == takio::AudioFormat::Unknown);
            bool const direct_file_wav =
                !from_stdin && topts.in_format_hint.empty() && !topts.raw_spec.valid && topts.target_pcm_bits == 0 &&
                takio::is_standard_uncompressed_wav_file(input_file);

            if (direct_stdin_wav || direct_file_wav) {
                if (use_takx) {
                    ret = do_takx_encode(input_file, output_file, cfg, takx_no_pitch, takx_no_sparse,
                                         takx_no_nlms, takx_no_adaptive, quiet);
                } else {
                    ret = do_encode(input_file, output_file, cfg, quiet);
                }
            } else {
                if (cfg.require_exact_file) {
                    throw std::runtime_error(
                        "--strict-archival requires an uncompressed RIFF/RF64 WAV source file");
                }
                takio::TempWavGuard temp_in;
                std::string eff_in_wav;
                bool is_orig_wav = false;
                std::map<std::string, std::string> ext_tags;
                takio::decode_foreign_to_wav(input_file, topts, temp_in, eff_in_wav, is_orig_wav, ext_tags);

                takenc::EncoderConfig eff_cfg = cfg;
                if (!is_orig_wav) eff_cfg.wave_metadata_mode = 0;
                if (topts.copy_tags) merge_extracted_tags(eff_cfg.ape_tags, ext_tags);

                if (use_takx) {
                    ret = do_takx_encode(eff_in_wav, output_file, eff_cfg, takx_no_pitch, takx_no_sparse,
                                         takx_no_nlms, takx_no_adaptive, quiet);
                } else {
                    ret = do_encode(eff_in_wav, output_file, eff_cfg, quiet);
                }
            }
        } else {
            takio::AudioFormat const out_fmt =
                (out_hint_fmt != takio::AudioFormat::Unknown) ? out_hint_fmt : out_ext_fmt;
            bool const direct_wav_decode =
                test_only ||
                ((out_fmt == takio::AudioFormat::Wav || out_fmt == takio::AudioFormat::Unknown) &&
                 topts.out_codec.empty() && topts.target_pcm_bits == 0 && !topts.raw_spec.valid);

            if (direct_wav_decode) {
                if (use_takx) {
                    ret = do_takx_decode(input_file, output_file, test_only, check_md5, quiet,
                                         no_correction, explicit_corr_file, require_correction,
                                         cfg.threads, seek_spec);
                } else {
                    ret = do_decode(input_file, output_file, test_only, check_md5, quiet,
                                    no_correction, explicit_corr_file, require_correction, seek_spec, cfg.threads);
                }
            } else {
                takio::TempWavGuard dec_wav;
                dec_wav.path = takio::make_unique_temp_path("_dec.wav");

                std::map<std::string, std::string> out_tags;
                if (topts.copy_tags && !from_stdin) {
                    if (use_takx) {
                        out_tags = takx::TakxCodec::inspect_file(input_file).tags;
                    } else {
                        out_tags = extract_tak_ape_tags(input_file);
                    }
                }
                for (const auto &[k, v] : cfg.ape_tags) out_tags[k] = v;

                int const drc = use_takx
                                    ? do_takx_decode(input_file, dec_wav.path, false, check_md5, quiet,
                                                     no_correction, explicit_corr_file, require_correction,
                                                     cfg.threads, seek_spec)
                                    : do_decode(input_file, dec_wav.path, false, check_md5, quiet,
                                                no_correction, explicit_corr_file, require_correction, seek_spec,
                                                cfg.threads);
                if (drc != 0) return drc;

                takio::encode_wav_to_foreign(dec_wav.path, output_file, out_fmt, topts, out_tags);
                ret = 0;
            }
        }
    } catch (const std::exception &e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }

    pause_if_requested(to_stdout);

    return ret;
}
