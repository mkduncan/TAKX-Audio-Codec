// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "takx/takx_codec.hpp"
#include "takx_codec_internal.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace {
    struct FuzzEncodeStats {
        std::array<std::atomic<uint64_t>, 6> total{};
        std::array<std::atomic<uint64_t>, 6> multiframe{};
    };

    FuzzEncodeStats &stats() noexcept {
        static FuzzEncodeStats s;
        return s;
    }

    void print_stats_atexit() noexcept {
        const auto &s = stats();
        static constexpr std::array<const char *, 6> kNames = {"p0", "p1", "p2", "p3", "p4", "p4m"};
        uint64_t tot_all = 0;
        for (size_t i = 0; i < 6u; ++i) tot_all += s.total[i].load(std::memory_order_relaxed);
        std::fprintf(stderr, "FUZZ_TAKX_ENCODE_MULTIFRAME_SUMMARY total_inputs=%llu",
                     static_cast<unsigned long long>(tot_all));
        for (size_t i = 0; i < 6u; ++i) {
            std::fprintf(stderr, " %s=%llu/%llu", kNames[i],
                         static_cast<unsigned long long>(s.multiframe[i].load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(s.total[i].load(std::memory_order_relaxed)));
        }
        std::fprintf(stderr, "\n");
        std::fflush(stderr);
    }

    void ensure_atexit_registered() noexcept {
        static std::once_flag once;
        std::call_once(once, []() { std::atexit(print_stats_atexit); });
    }

    int fixed_preset_from_env() noexcept {
        static const int val = []() noexcept -> int {
#ifdef _MSC_VER
            char buf[8]{};
            size_t len = 0;
            if (getenv_s(&len, buf, sizeof(buf), "TAKX_FUZZ_PRESET") != 0 || len != 2u) return -1;
            char const c = buf[0];
#else
            const char *env = std::getenv("TAKX_FUZZ_PRESET");
            if (env == nullptr || env[0] == '\0' || env[1] != '\0') return -1;
            char const c = env[0];
#endif
            return (c >= '0' && c <= '5') ? static_cast<int>(c - '0') : -1;
        }();
        return val;
    }

    // Matches takx_encode.cpp base_frame_samples selection so the fuzzer knows how many sample
    // frames cross the first frame boundary for each (preset, sample_rate, format).
    size_t expected_base_frame_samples(int p_sel, uint32_t sample_rate, takx::SampleFormat fmt) noexcept {
        int const preset = (p_sel <= 4) ? p_sel : 4;
        bool const max_comp = (p_sel == 5);
        int base =
            (preset == 0) ? 8192 : ((preset == 1) ? 12288 : ((preset == 2) ? 16384 : (max_comp ? 49152 : 32768)));
        if (sample_rate > 96000u)
            base = (preset >= 3) ? 24576 : std::min(65536, (base * 3) / 2);
        else if (sample_rate > 48000u)
            base = std::min(49152, (base * 5) / 4);
        else if (preset >= 3 && sample_rate <= 16000u)
            base = 8192;
        if (preset >= 3 && (fmt == takx::SampleFormat::Float32 || fmt == takx::SampleFormat::Float64))
            base = std::min(base, 24576);
        return static_cast<size_t>(base);
    }

    // Counts actual kChunkAudioFrame chunks directly on the encoded TKX2 wire bytes and cross-checks
    // the 49-byte footer's total_frames field. Aborts on malformed framing.
    uint64_t count_wire_audio_frames(const std::string &stream) noexcept {
        using namespace takx::codec_detail;
        size_t const n = stream.size();
        if (n < kHeaderSize + kFooterSize) std::abort();
        const auto *buf = reinterpret_cast<const uint8_t *>(stream.data());
        if (std::memcmp(buf, "TKX2", 4u) != 0) std::abort();
        size_t off = kHeaderSize;
        uint64_t frames = 0;
        while (off < n) {
            uint8_t const type = buf[off];
            if (type == kChunkFooter) {
                if (off + kFooterSize != n) std::abort();
                if (std::memcmp(buf + off + 45u, "2XKT", 4u) != 0) std::abort();
                uint64_t const footer_frames = read_u64(buf + off + 9u);
                if (footer_frames != frames) std::abort();
                return frames;
            }
            if (n - off < 13u) std::abort();
            uint64_t const plen = read_u64(buf + off + 1u);
            if (plen > n - off - 13u) std::abort();
            if (type == kChunkAudioFrame) ++frames;
            off += 13u + static_cast<size_t>(plen);
        }
        std::abort();
    }
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    ensure_atexit_registered();
    if (size < 4u || size > (256u << 10)) return 0;

    static constexpr std::array<takx::SampleFormat, 5> kFormats = {
        takx::SampleFormat::Int8,  takx::SampleFormat::Int16,   takx::SampleFormat::Int24,
        takx::SampleFormat::Int32, takx::SampleFormat::Float32,
    };
    static constexpr std::array<uint32_t, 16> kSampleRates = {
        8000u,  11025u,  16000u,  22050u,  32000u, 44100u,  48000u, 88200u,
        96000u, 176400u, 192000u, 384000u, 1u,     768000u, 12000u, 24000u,
    };
    static constexpr std::array<uint32_t, 5> kLowSampleRates = {8000u, 11025u, 12000u, 16000u, 1u};
    static constexpr std::array<uint32_t, 10> kStdSampleRates = {
        8000u, 11025u, 12000u, 16000u, 22050u, 24000u, 32000u, 44100u, 48000u, 1u,
    };

    takx::SampleFormat const fmt = kFormats[(data[0] >> 4) % 5u];
    int const forced_preset = fixed_preset_from_env();
    int const p_sel = (forced_preset >= 0) ? forced_preset : static_cast<int>(data[2] % 6u);
    bool const adaptive_frames = (data[1] & 0x10u) == 0u;
    bool const write_md5 = (data[3] & 0x01u) == 0u;
    bool const write_seek = (data[3] & 0x02u) == 0u;
    bool const expand_mode = (data[3] & 0x0Cu) != 0u;
    bool const prefer_low_sr = (data[3] & 0x30u) != 0u;
    bool const expand_multich = (data[3] & 0xC0u) == 0xC0u;

    uint16_t channels = static_cast<uint16_t>(1u + ((data[0] & 0x0Fu) % 6u));
    if (expand_mode && !expand_multich) channels = 1u;

    uint32_t sample_rate = kSampleRates[data[1] & 0x0Fu];
    if (prefer_low_sr) {
        if (p_sel >= 3) {
            sample_rate = kLowSampleRates[(data[1] & 0x0Fu) % 5u];
        } else {
            sample_rate = kStdSampleRates[(data[1] & 0x0Fu) % 10u];
        }
    }

    uint32_t const bps = static_cast<uint32_t>(takx::format_bits_per_sample(fmt));
    size_t const block_align = static_cast<size_t>(channels) * (bps / 8u);
    size_t const base_frame = expected_base_frame_samples(p_sel, sample_rate, fmt);

    // Budget total sample*channel count per preset so 1-ch and 2-ch inputs cross >= 2 frames on every
    // preset (-p0..-p4m) without exceeding libFuzzer's per-input timeout under ASan+UBSan:
    //   -p0 (8192):  up to 65536 total samples
    //   -p1 (12288): up to 76800 total samples
    //   -p2 (16384 at sr <= 48 kHz): up to 34816 total samples
    //   -p3/-p4/-p4m (8192 at sr <= 16 kHz): up to 17408 total samples (1-ch: 17408 = 3 frames; 2-ch: 8704 = 2 frames)
    static constexpr std::array<size_t, 6> kMaxTotalSamples = {
        65536u, 76800u, 34816u, 17408u, 17408u, 17408u,
    };
    static constexpr std::array<size_t, 6> kShortSingleCap = {
        4096u, 2048u, 2048u, 1024u, 1024u, 1024u,
    };
    size_t const max_frames = std::max<size_t>(1u, kMaxTotalSamples[static_cast<size_t>(p_sel)] / channels);

    size_t const payload_off = (expand_mode && size >= 6u) ? 6u : 4u;
    const uint8_t *payload = data + payload_off;
    size_t const payload_len = size - payload_off;

    size_t n_frames = 0;
    std::vector<uint8_t> expanded_pcm;
    if (expand_mode && size >= 6u && payload_len > 0u) {
        // Deterministically expand a compact fuzzer payload past base_frame (with distinct variation
        // across successive frames) so libFuzzer stays fast mutating small inputs while exercising
        // multi-frame 1-vs-4-thread parallelism at every preset. When (preset, sr, channels) cannot
        // cross base_frame within max_frames, keep the expanded single-frame input lean instead of
        // burning seconds on a huge single-frame encode.
        if (base_frame >= max_frames) {
            n_frames =
                std::min(max_frames, std::max<size_t>(1u, kShortSingleCap[static_cast<size_t>(p_sel)] / channels));
        } else {
            size_t const extra = size_t{1} + static_cast<size_t>(data[4] & 0x3Fu) * size_t{4};
            n_frames = std::min(max_frames, base_frame + extra);
        }
        size_t const pcm_bytes = n_frames * block_align;
        expanded_pcm.resize(pcm_bytes);
        uint8_t const step = data[5];
        uint8_t mix = static_cast<uint8_t>(data[0] ^ data[2] ^ step);
        size_t pos = 0;
        size_t tile_idx = 0;
        while (pos < pcm_bytes) {
            size_t const chunk = std::min(payload_len, pcm_bytes - pos);
            uint8_t const xor_mask = static_cast<uint8_t>(mix ^ static_cast<uint8_t>(tile_idx * (step | 1u)));
            for (size_t i = 0; i < chunk; ++i) expanded_pcm[pos + i] = static_cast<uint8_t>(payload[i] ^ xor_mask);
            pos += chunk;
            ++tile_idx;
        }
    } else {
        n_frames = std::min(max_frames, payload_len / block_align);
    }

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
        const uint8_t *src = expanded_pcm.empty() ? payload : expanded_pcm.data();
        in_wav.append(reinterpret_cast<const char *>(src), pcm_bytes);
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
    takx::TakxEncodeResult res_t1{};
    takx::TakxEncodeResult res_t4{};
    try {
        {
            std::istringstream wi(in_wav);
            std::ostringstream to;
            cfg.threads = 1;
            res_t1 = takx::TakxCodec::encode_stream(wi, to, cfg, in_wav.size());
            enc_t1 = to.str();
        }
        {
            std::istringstream wi(in_wav);
            std::ostringstream to;
            cfg.threads = 4;
            res_t4 = takx::TakxCodec::encode_stream(wi, to, cfg, in_wav.size());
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

    uint64_t const wire_frames = count_wire_audio_frames(enc_t1);
    if (res_t1.total_frames != wire_frames || res_t4.total_frames != wire_frames) std::abort();

    auto &s = stats();
    s.total[static_cast<size_t>(p_sel)].fetch_add(1u, std::memory_order_relaxed);
    if (wire_frames >= 2u) s.multiframe[static_cast<size_t>(p_sel)].fetch_add(1u, std::memory_order_relaxed);
    return 0;
}
