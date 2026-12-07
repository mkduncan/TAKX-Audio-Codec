// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
// Minimal C++20 library consumer example for TAKX Audio Codec.
// Links takx_core and tak_io, synthesizes a short 16-bit stereo WAV in a
// temporary directory, encodes to .takx, inspects metadata, decodes with MD5
// verification, confirms whole-file byte identity, and removes temp files.

#include "tak_io/audio_transcoder.hpp"
#include "takx/takx_codec.hpp"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>

namespace {

    void write_le16(std::vector<uint8_t> &out, uint16_t v) {
        out.push_back(static_cast<uint8_t>(v & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    }

    void write_le32(std::vector<uint8_t> &out, uint32_t v) {
        out.push_back(static_cast<uint8_t>(v & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    }

    std::vector<uint8_t> make_sample_wav_bytes() {
        constexpr uint32_t kSampleRate = 44100u;
        constexpr uint16_t kChannels = 2u;
        constexpr uint16_t kBitsPerSample = 16u;
        constexpr uint32_t kNumFrames = 4410u; // 0.1 s
        constexpr uint32_t kDataBytes = kNumFrames * kChannels * (kBitsPerSample / 8u);
        constexpr double kTwoPi = 6.28318530717958647692;

        std::vector<uint8_t> buf;
        buf.reserve(44u + kDataBytes);
        buf.insert(buf.end(), {'R', 'I', 'F', 'F'});
        write_le32(buf, 36u + kDataBytes);
        buf.insert(buf.end(), {'W', 'A', 'V', 'E'});
        buf.insert(buf.end(), {'f', 'm', 't', ' '});
        write_le32(buf, 16u);
        write_le16(buf, 1u); // PCM
        write_le16(buf, kChannels);
        write_le32(buf, kSampleRate);
        write_le32(buf, kSampleRate * kChannels * (kBitsPerSample / 8u));
        write_le16(buf, static_cast<uint16_t>(kChannels * (kBitsPerSample / 8u)));
        write_le16(buf, kBitsPerSample);
        buf.insert(buf.end(), {'d', 'a', 't', 'a'});
        write_le32(buf, kDataBytes);

        for (uint32_t i = 0; i < kNumFrames; ++i) {
            double const t = static_cast<double>(i) / static_cast<double>(kSampleRate);
            auto const l = static_cast<int16_t>(std::lround(16000.0 * std::sin(kTwoPi * 440.0 * t)));
            auto const r = static_cast<int16_t>(std::lround(14000.0 * std::sin(kTwoPi * 660.0 * t)));
            write_le16(buf, static_cast<uint16_t>(l));
            write_le16(buf, static_cast<uint16_t>(r));
        }
        return buf;
    }

    std::vector<uint8_t> read_all_bytes(const std::filesystem::path &p) {
        std::ifstream ifs(p, std::ios::binary | std::ios::ate);
        if (!ifs) return {};
        auto const sz = static_cast<size_t>(ifs.tellg());
        ifs.seekg(0, std::ios::beg);
        std::vector<uint8_t> data(sz);
        if (sz > 0) ifs.read(reinterpret_cast<char *>(data.data()), static_cast<std::streamsize>(sz));
        return data;
    }

} // namespace

int main() {
    namespace fs = std::filesystem;
    std::string const wav_path = takio::make_unique_temp_path("_example_in.wav");
    std::string const takx_path = takio::make_unique_temp_path("_example_out.takx");
    std::string const dec_path = takio::make_unique_temp_path("_example_dec.wav");

    struct Cleanup {
        std::string a, b, c;
        ~Cleanup() {
            std::error_code ec;
            fs::remove(a, ec);
            fs::remove(b, ec);
            fs::remove(c, ec);
        }
    } cleanup{wav_path, takx_path, dec_path};

    auto const orig_bytes = make_sample_wav_bytes();
    {
        std::ofstream ofs(wav_path, std::ios::binary);
        ofs.write(reinterpret_cast<const char *>(orig_bytes.data()), static_cast<std::streamsize>(orig_bytes.size()));
    }

    if (takio::detect_format_from_path(takx_path) != takio::AudioFormat::Takx) {
        std::cerr << "Unexpected format detection for .takx\n";
        return 1;
    }

    takx::TakxConfig cfg;
    cfg.preset = 2;
    auto const enc = takx::TakxCodec::encode_file(wav_path, takx_path, cfg);

    auto const info = takx::TakxCodec::inspect_file(takx_path);
    if (info.channels != 2u || info.sample_rate != 44100u || info.total_samples != 4410u) {
        std::cerr << "Unexpected stream metadata\n";
        return 1;
    }

    takx::TakxDecodeOptions dec_opts;
    dec_opts.verify_md5 = true;
    auto const dec = takx::TakxCodec::decode_file(takx_path, dec_path, dec_opts);

    auto const dec_bytes = read_all_bytes(dec_path);
    if (!dec.md5_verified || dec_bytes != orig_bytes) {
        std::cerr << "Roundtrip mismatch!\n";
        return 1;
    }

    std::cout << "TAKX Audio Codec " << takx::kVersionString << " library example OK: " << enc.output_bytes << " B / "
              << enc.input_pcm_bytes << " B PCM (MD5 verified, byte-exact WAV)\n";
    return 0;
}
