// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/takx_codec.hpp"
#include "takx_codec_internal.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <sstream>
#include <string>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 4u || size > (256u << 10)) return 0;

    static constexpr std::array<takx::SampleFormat, 5> kFormats = {
        takx::SampleFormat::Int8,  takx::SampleFormat::Int16,   takx::SampleFormat::Int24,
        takx::SampleFormat::Int32, takx::SampleFormat::Float32,
    };
    static constexpr std::array<uint32_t, 16> kSampleRates = {
        8000u,  11025u,  16000u,  22050u,  32000u, 44100u,  48000u, 88200u,
        96000u, 176400u, 192000u, 384000u, 1u,     768000u, 12000u, 24000u,
    };

    uint16_t const channels = static_cast<uint16_t>(1u + ((data[0] & 0x0Fu) % 6u));
    takx::SampleFormat const fmt = kFormats[(data[0] >> 4) % 5u];
    uint32_t const sample_rate = kSampleRates[data[1] & 0x0Fu];
    bool const adaptive_frames = (data[1] & 0x10u) == 0u;
    int const p_sel = static_cast<int>(data[2] % 6u);
    bool const write_md5 = (data[3] & 0x01u) == 0u;
    bool const write_seek = (data[3] & 0x02u) == 0u;

    uint32_t const bps = static_cast<uint32_t>(takx::format_bits_per_sample(fmt));
    size_t const block_align = static_cast<size_t>(channels) * (bps / 8u);
    size_t const avail_bytes = size - 4u;
    size_t n_frames = avail_bytes / block_align;

    // Keep per-input encode time well below libFuzzer's timeout under ASan+UBSan -O1 while allowing
    // multi-frame inputs at -p0 (base frame 8,192) and -p1 (12,288) to exercise 4-thread parallelism.
    static constexpr std::array<size_t, 6> kMaxTotalSamples = {
        32768u, 16384u, 2048u, 1024u, 512u, 512u,
    };
    size_t const max_frames = std::max<size_t>(1u, kMaxTotalSamples[static_cast<size_t>(p_sel)] / channels);
    if (n_frames > max_frames) n_frames = max_frames;

    takx::TakxStreamInfo info{};
    info.format = fmt;
    info.bits_per_sample = static_cast<uint8_t>(bps);
    info.sample_rate = sample_rate;
    info.channels = channels;
    info.channel_mask = (channels == 6u) ? 0x3Fu : 0u;
    info.total_samples = static_cast<uint64_t>(n_frames);

    std::vector<uint8_t> const wav_hdr = takx::codec_detail::build_wav_header(info, info.total_samples, false);
    size_t const pcm_bytes = n_frames * block_align;
    std::string in_wav;
    in_wav.reserve(wav_hdr.size() + pcm_bytes);
    in_wav.append(reinterpret_cast<const char *>(wav_hdr.data()), wav_hdr.size());
    if (pcm_bytes > 0u) {
        in_wav.append(reinterpret_cast<const char *>(data + 4u), pcm_bytes);
    }

    takx::TakxConfig cfg{};
    cfg.preset = (p_sel <= 4) ? p_sel : 4;
    cfg.max_compression = (p_sel == 5);
    cfg.enable_adaptive_frames = adaptive_frames;
    cfg.write_md5 = write_md5;
    cfg.write_seek_table = write_seek;
    cfg.wave_metadata_mode = 1;

    std::string enc_t1;
    std::string enc_t4;
    std::string dec_wav;
    try {
        {
            std::istringstream wi(in_wav);
            std::ostringstream to;
            cfg.threads = 1;
            (void)takx::TakxCodec::encode_stream(wi, to, cfg, in_wav.size());
            enc_t1 = to.str();
        }
        {
            std::istringstream wi(in_wav);
            std::ostringstream to;
            cfg.threads = 4;
            (void)takx::TakxCodec::encode_stream(wi, to, cfg, in_wav.size());
            enc_t4 = to.str();
        }
        {
            std::istringstream ti(enc_t1);
            std::ostringstream wo;
            takx::TakxDecodeOptions dopts{};
            dopts.verify_md5 = write_md5;
            dopts.restore_wave_meta = true;
            dopts.threads = 1;
            (void)takx::TakxCodec::decode_stream(ti, &wo, dopts);
            dec_wav = wo.str();
        }
    } catch (const std::exception &) {
        std::abort();
    }

    if (enc_t1 != enc_t4) std::abort();
    if (dec_wav != in_wav) std::abort();
    return 0;
}
