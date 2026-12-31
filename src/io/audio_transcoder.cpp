// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#include "audio_transcoder_internal.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifdef _MSC_VER
#include <Windows.h>
#else
#include <windows.h>
#endif
#include <fcntl.h>
#include <io.h>
#else
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace takio {

    using namespace detail;

    TempWavGuard::~TempWavGuard() noexcept {
        if (!path.empty()) {
            // Not with std::filesystem: that needs memory, of which there may be none while an exception is thrown.
            std::remove(path.c_str());
            path.clear();
        }
    }

    // =========================================================================
    // Public takio:: Multi-Format Discovery & Transcoding Implementation
    // =========================================================================
    bool parse_raw_spec(const std::string &spec, RawAudioSpec &out, std::string &err) {
        out = RawAudioSpec{};
        size_t const c1 = spec.find(':');
        size_t const c2 = (c1 != std::string::npos) ? spec.find(':', c1 + 1u) : std::string::npos;
        if (c1 == std::string::npos || c2 == std::string::npos) {
            err = "Expected --raw=<sample_rate>:<channels>:<format> (e.g. 44100:2:s16le or 48000:2:f32le)";
            return false;
        }
        auto parse_pos_int = [](const std::string &s, int &val_out) -> bool {
            if (s.empty()) return false;
            char *end = nullptr;
            long const v = std::strtol(s.c_str(), &end, 10);
            if (end != s.c_str() + s.size() || v < 0 || v > 10000000L) return false;
            val_out = static_cast<int>(v);
            return true;
        };
        int sr = 0;
        int ch = 0;
        bool const ok_nums =
            parse_pos_int(spec.substr(0u, c1), sr) && parse_pos_int(spec.substr(c1 + 1u, c2 - c1 - 1u), ch);
        std::string const fm = to_lower_ascii(spec.substr(c2 + 1u));
        if (!ok_nums || sr < 100 || sr > 768000 || ch < 1 || ch > 64) {
            err = "Invalid raw sample_rate (100..768000) or channel count (1..64)";
            return false;
        }
        out.sample_rate = static_cast<uint32_t>(sr);
        out.channels = static_cast<uint16_t>(ch);
        if (fm == "u8") {
            out.bits_per_sample = 8;
            out.is_unsigned = true;
        } else if (fm == "s8") {
            out.bits_per_sample = 8;
            out.is_unsigned = false;
        } else if (fm == "s16le" || fm == "s16") {
            out.bits_per_sample = 16;
        } else if (fm == "s16be") {
            out.bits_per_sample = 16;
            out.big_endian = true;
        } else if (fm == "u16le") {
            out.bits_per_sample = 16;
            out.is_unsigned = true;
        } else if (fm == "u16be") {
            out.bits_per_sample = 16;
            out.is_unsigned = true;
            out.big_endian = true;
        } else if (fm == "s24le" || fm == "s24") {
            out.bits_per_sample = 24;
        } else if (fm == "s24be") {
            out.bits_per_sample = 24;
            out.big_endian = true;
        } else if (fm == "s32le" || fm == "s32") {
            out.bits_per_sample = 32;
        } else if (fm == "s32be") {
            out.bits_per_sample = 32;
            out.big_endian = true;
        } else if (fm == "f32le" || fm == "f32") {
            out.bits_per_sample = 32;
            out.is_float = true;
        } else if (fm == "f32be") {
            out.bits_per_sample = 32;
            out.is_float = true;
            out.big_endian = true;
        } else if (fm == "f64le" || fm == "f64") {
            out.bits_per_sample = 64;
            out.is_float = true;
        } else if (fm == "f64be") {
            out.bits_per_sample = 64;
            out.is_float = true;
            out.big_endian = true;
        } else if (fm == "ulaw" || fm == "mulaw") {
            out.bits_per_sample = 8;
            out.is_ulaw = true;
        } else if (fm == "alaw") {
            out.bits_per_sample = 8;
            out.is_alaw = true;
        } else {
            err = "Unknown raw sample format '" + fm +
                  "' (expected u8, s8, s16le/be, s24le/be, s32le/be, f32le/be, f64le/be, ulaw, alaw)";
            return false;
        }
        out.valid = true;
        return true;
    }

    AudioFormat parse_format_name(const std::string &name) {
        std::string s = to_lower_ascii(name);
        if (!s.empty() && s.front() == '.') s.erase(s.begin());
        if (s == "wav" || s == "wave") return AudioFormat::Wav;
        if (s == "rf64") return AudioFormat::Rf64;
        if (s == "w64" || s == "wave64") return AudioFormat::Wave64;
        if (s == "aif" || s == "aiff" || s == "aifc") return AudioFormat::Aiff;
        if (s == "caf") return AudioFormat::Caf;
        if (s == "au" || s == "snd") return AudioFormat::Au;
        if (s == "raw" || s == "pcm") return AudioFormat::Raw;
        if (s == "flac") return AudioFormat::Flac;
        if (s == "wv" || s == "wavpack") return AudioFormat::WavPack;
        if (s == "alac") return AudioFormat::Alac;
        if (s == "m4a" || s == "mp4") return AudioFormat::M4a;
        if (s == "ape" || s == "mac") return AudioFormat::Ape;
        if (s == "tta") return AudioFormat::Tta;
        if (s == "qoa") return AudioFormat::Qoa;
        if (s == "mp3") return AudioFormat::Mp3;
        if (s == "opus") return AudioFormat::Opus;
        if (s == "ogg" || s == "oga" || s == "vorbis") return AudioFormat::Vorbis;
        if (s == "aac") return AudioFormat::Aac;
        if (s == "ac3") return AudioFormat::Ac3;
        if (s == "eac3" || s == "ec3") return AudioFormat::Eac3;
        if (s == "mp2") return AudioFormat::Mp2;
        if (s == "wma" || s == "asf") return AudioFormat::Wma;
        if (s == "ulaw" || s == "mulaw" || s == "ul") return AudioFormat::Ulaw;
        if (s == "alaw" || s == "al") return AudioFormat::Alaw;
        if (s == "tak") return AudioFormat::Tak;
        if (s == "takx") return AudioFormat::Takx;
        if (s == "shn" || s == "mlp" || s == "thd" || s == "truehd" || s == "mpc" || s == "amr" || s == "webm" ||
            s == "mka" || s == "dsf" || s == "dff") {
            return AudioFormat::OtherFFmpeg;
        }
        return AudioFormat::Unknown;
    }

    AudioFormat detect_format_from_path(const std::string &path) {
        if (path.empty() || path == "-") return AudioFormat::Unknown;
        size_t const dot = path.find_last_of('.');
        size_t const sep = path.find_last_of("/\\");
        if (dot == std::string::npos || (sep != std::string::npos && dot < sep)) {
            return AudioFormat::Unknown;
        }
        return parse_format_name(path.substr(dot + 1u));
    }

    AudioFormat detect_format_from_magic(const uint8_t *bytes, size_t len) {
        if (bytes == nullptr || len < 4u) return AudioFormat::Unknown;
        if (std::memcmp(bytes, "tBaK", 4) == 0) return AudioFormat::Tak;
        if (std::memcmp(bytes, "TKX2", 4) == 0) return AudioFormat::Takx;
        if (len >= 12u && std::memcmp(bytes, "RIFF", 4) == 0 && std::memcmp(bytes + 8u, "WAVE", 4) == 0)
            return AudioFormat::Wav;
        if (len >= 12u && std::memcmp(bytes, "RF64", 4) == 0 && std::memcmp(bytes + 8u, "WAVE", 4) == 0)
            return AudioFormat::Rf64;
        if (len >= 16u && std::memcmp(bytes, "riff\x2E\x91\xCF\x11\xA5\xD6\x28\xDB\x04\xC1\x00\x00", 16) == 0)
            return AudioFormat::Wave64;
        if (len >= 12u && std::memcmp(bytes, "FORM", 4) == 0 &&
            (std::memcmp(bytes + 8u, "AIFF", 4) == 0 || std::memcmp(bytes + 8u, "AIFC", 4) == 0))
            return AudioFormat::Aiff;
        if (std::memcmp(bytes, "caff", 4) == 0) return AudioFormat::Caf;
        if (std::memcmp(bytes, ".snd", 4) == 0) return AudioFormat::Au;
        if (std::memcmp(bytes, "fLaC", 4) == 0) return AudioFormat::Flac;
        if (std::memcmp(bytes, "qoaf", 4) == 0) return AudioFormat::Qoa;
        if (std::memcmp(bytes, "wvpk", 4) == 0) return AudioFormat::WavPack;
        if (std::memcmp(bytes, "MAC ", 4) == 0) return AudioFormat::Ape;
        if (std::memcmp(bytes, "TTA1", 4) == 0) return AudioFormat::Tta;
        if (len >= 12u && std::memcmp(bytes + 4u, "ftyp", 4) == 0) return AudioFormat::M4a;
        if (std::memcmp(bytes, "OggS", 4) == 0) {
            if (len >= 36u && std::memcmp(bytes + 28u, "OpusHead", 8) == 0) return AudioFormat::Opus;
            return AudioFormat::Vorbis;
        }
        if (std::memcmp(bytes, "ID3", 3) == 0) {
            // Check whether an ID3v2 header precedes a fLaC marker
            if (len >= 10u) {
                uint32_t const sz =
                    ((static_cast<uint32_t>(bytes[6] & 0x7Fu) << 21) | (static_cast<uint32_t>(bytes[7] & 0x7Fu) << 14) |
                     (static_cast<uint32_t>(bytes[8] & 0x7Fu) << 7) | static_cast<uint32_t>(bytes[9] & 0x7Fu)) +
                    10u;
                if (sz + 4u <= len && std::memcmp(bytes + sz, "fLaC", 4) == 0) return AudioFormat::Flac;
            }
            return AudioFormat::Mp3;
        }
        if (bytes[0] == 0xFFu && (bytes[1] & 0xF6u) == 0xF0u) return AudioFormat::Aac;
        if (bytes[0] == 0xFFu && (bytes[1] & 0xE0u) == 0xE0u) return AudioFormat::Mp3;
        if (bytes[0] == 0x0Bu && bytes[1] == 0x77u) return AudioFormat::Ac3;
        static constexpr uint8_t kAsfGuid[8] = {0x30, 0x26, 0xB2, 0x75, 0x8E, 0x66, 0xCF, 0x11};
        if (len >= 8u && std::memcmp(bytes, kAsfGuid, 8) == 0) return AudioFormat::Wma;
        return AudioFormat::Unknown;
    }

    std::string default_extension_for_format(AudioFormat fmt) {
        switch (fmt) {
        case AudioFormat::Wav:
            return ".wav";
        case AudioFormat::Rf64:
            return ".rf64";
        case AudioFormat::Wave64:
            return ".w64";
        case AudioFormat::Aiff:
            return ".aiff";
        case AudioFormat::Caf:
            return ".caf";
        case AudioFormat::Au:
            return ".au";
        case AudioFormat::Raw:
            return ".raw";
        case AudioFormat::Flac:
            return ".flac";
        case AudioFormat::WavPack:
            return ".wv";
        case AudioFormat::Alac:
            return ".m4a";
        case AudioFormat::M4a:
            return ".m4a";
        case AudioFormat::Ape:
            return ".ape";
        case AudioFormat::Tta:
            return ".tta";
        case AudioFormat::Qoa:
            return ".qoa";
        case AudioFormat::Mp3:
            return ".mp3";
        case AudioFormat::Opus:
            return ".opus";
        case AudioFormat::Vorbis:
            return ".ogg";
        case AudioFormat::Aac:
            return ".aac";
        case AudioFormat::Ac3:
            return ".ac3";
        case AudioFormat::Eac3:
            return ".eac3";
        case AudioFormat::Mp2:
            return ".mp2";
        case AudioFormat::Wma:
            return ".wma";
        case AudioFormat::Ulaw:
            return ".ulaw";
        case AudioFormat::Alaw:
            return ".alaw";
        case AudioFormat::Tak:
            return ".tak";
        case AudioFormat::Takx:
            return ".takx";
        default:
            return "";
        }
    }

    std::string format_display_name(AudioFormat fmt) {
        switch (fmt) {
        case AudioFormat::Wav:
            return "WAV";
        case AudioFormat::Rf64:
            return "RF64";
        case AudioFormat::Wave64:
            return "Sony Wave64";
        case AudioFormat::Aiff:
            return "Apple AIFF/AIFC";
        case AudioFormat::Caf:
            return "Apple CAF";
        case AudioFormat::Au:
            return "Sun/NeXT AU";
        case AudioFormat::Raw:
            return "Raw PCM/Float";
        case AudioFormat::Flac:
            return "FLAC";
        case AudioFormat::WavPack:
            return "WavPack";
        case AudioFormat::Alac:
            return "Apple Lossless (ALAC)";
        case AudioFormat::M4a:
            return "M4A (ALAC/AAC)";
        case AudioFormat::Ape:
            return "Monkey's Audio (APE)";
        case AudioFormat::Tta:
            return "True Audio (TTA)";
        case AudioFormat::Qoa:
            return "Quite OK Audio (QOA)";
        case AudioFormat::Mp3:
            return "MP3";
        case AudioFormat::Opus:
            return "Opus";
        case AudioFormat::Vorbis:
            return "Ogg Vorbis";
        case AudioFormat::Aac:
            return "AAC";
        case AudioFormat::Ac3:
            return "Dolby AC-3";
        case AudioFormat::Eac3:
            return "Dolby E-AC-3";
        case AudioFormat::Mp2:
            return "MP2";
        case AudioFormat::Wma:
            return "Windows Media Audio";
        case AudioFormat::Ulaw:
            return "ITU-T G.711 mu-law";
        case AudioFormat::Alaw:
            return "ITU-T G.711 A-law";
        case AudioFormat::Tak:
            return "TAK 2.3.3";
        case AudioFormat::Takx:
            return "TAK-X " TAKX_FORMAT_VERSION_STRING;
        case AudioFormat::OtherFFmpeg:
            return "FFmpeg Audio";
        case AudioFormat::Unknown:
            return "Unknown";
        }
        return "Unknown";
    }

    bool is_lossy_format(AudioFormat fmt, const std::string &out_codec) {
        std::string const oc = to_lower_ascii(out_codec);
        if (oc == "ulaw" || oc == "mulaw" || oc == "alaw" || oc == "adpcm" || oc == "ima_adpcm" || oc == "aac" ||
            oc == "mp3" || oc == "libmp3lame" || oc == "opus" || oc == "libopus" || oc == "vorbis" ||
            oc == "libvorbis" || oc == "ac3" || oc == "eac3" || oc == "mp2" || oc == "wmav2") {
            return true;
        }
        switch (fmt) {
        case AudioFormat::Qoa:
        case AudioFormat::Mp3:
        case AudioFormat::Opus:
        case AudioFormat::Vorbis:
        case AudioFormat::Aac:
        case AudioFormat::Ac3:
        case AudioFormat::Eac3:
        case AudioFormat::Mp2:
        case AudioFormat::Wma:
        case AudioFormat::Ulaw:
        case AudioFormat::Alaw:
            return true;
        default:
            return false;
        }
    }

    bool is_standard_uncompressed_wav_file(const std::string &path) {
        if (path.empty() || path == "-") return false;
        AudioFormat const ext_fmt = detect_format_from_path(path);
        if (ext_fmt != AudioFormat::Wav && ext_fmt != AudioFormat::Rf64) return false;

        std::ifstream ifs(path, std::ios::binary);
        if (!ifs) return true; // Let standard WavReader emit its canonical file-open error
        uint8_t buf[256]{};
        ifs.read(reinterpret_cast<char *>(buf), sizeof(buf));
        auto const got = static_cast<size_t>(ifs.gcount());
        if (got < 12u) return true; // Let standard WavReader handle short/corrupt .wav files

        if ((std::memcmp(buf, "RIFF", 4) != 0 && std::memcmp(buf, "RF64", 4) != 0) ||
            std::memcmp(buf + 8u, "WAVE", 4) != 0) {
            AudioFormat const mfmt = detect_format_from_magic(buf, got);
            if (mfmt != AudioFormat::Unknown && mfmt != AudioFormat::Wav && mfmt != AudioFormat::Rf64) {
                return false; // Misnamed foreign audio file (e.g. FLAC named .wav)
            }
            return true;
        }

        size_t pos = 12u;
        while (pos + 8u <= got) {
            uint32_t const csz = rd_le32(buf + pos + 4u);
            if (std::memcmp(buf + pos, "fmt ", 4) == 0 && pos + 10u <= got) {
                uint16_t const ftag = rd_le16(buf + pos + 8u);
                if (ftag == 1u || ftag == 3u) return true;
                if (ftag == 0xFFFEu && csz >= 40u && pos + 8u + 40u <= got) {
                    uint16_t const sub_tag = rd_le16(buf + pos + 8u + 24u);
                    return (sub_tag == 1u || sub_tag == 3u);
                }
                return false; // Compressed WAV (G.711 mu-law/A-law, IMA/MS-ADPCM, MP3-in-WAV, etc)
            }
            pos += 8u + static_cast<size_t>(csz) + static_cast<size_t>(csz & 1u);
        }
        return true;
    }

    std::string make_unique_temp_path(const std::string &suffix) {
        static std::atomic<uint64_t> s_seq{0};
        uint64_t const seq = s_seq.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
        auto const ticks = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#ifdef _WIN32
        uint64_t const pid = static_cast<uint64_t>(GetCurrentProcessId());
#else
        uint64_t const pid = static_cast<uint64_t>(getpid());
#endif
        std::error_code ec;
        std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
        if (ec || dir.empty()) dir = std::filesystem::current_path(ec);
        std::string const fname =
            "takc_tmp_" + std::to_string(pid) + "_" + std::to_string(ticks) + "_" + std::to_string(seq) + suffix;
        return (dir / fname).string();
    }

    void print_supported_formats(std::ostream &os) {
        os << "Supported Multi-Format Audio Codecs & Containers in takc:\n\n"
           << "  Native TAK Formats (Built-in, Lossless + Psychoacoustic Lossy/Hybrid):\n"
           << "    tak              Original TAK 2.3.3 (.tak / .takc)        [Read / Write / Cross-Transcode]\n"
           << "    takx             TAK-X " << takx::kFormatVersionString
           << " (.takx / .takxc)            [Read / Write / Cross-Transcode]\n\n"
           << "  Uncompressed & Broadcast PCM/Float Containers (100% Built-in C++20, Zero Dependencies):\n"
           << "    wav, rf64        RIFF WAVE & EBU RF64 (>4 GiB)            [Read / Write: Int8..32, Float32/64]\n"
           << "    w64              Sony Wave64 (>4 GiB)                     [Read / Write: Int8..32, Float32/64]\n"
           << "    aiff, aifc       Apple AIFF & AIFF-C (NONE/sowt/fl32/64)  [Read / Write: Int8..32, Float32/64]\n"
           << "    caf              Apple Core Audio Format (lpcm)           [Read / Write: Int8..32, Float32/64]\n"
           << "    au, snd          Sun / NeXT AU                            [Read / Write: Int8..32, Float32/64]\n"
           << "    raw, pcm         Headerless Raw (--raw=SR:CH:FMT)         [Read / Write: u8..f64le/be]\n\n"
           << "  Lossless Audio Codecs:\n"
           << "    flac             Free Lossless Audio Codec (RFC 9639)     [Read / Write: Built-in Native + FFmpeg]\n"
           << "    wv               WavPack (8/16/24/32-bit + Float32)       [Read / Write: FFmpeg bridge]\n"
           << "    alac, m4a        Apple Lossless (ALAC in .m4a)            [Read / Write: FFmpeg bridge]\n"
           << "    tta              True Audio (TTA)                         [Read / Write: FFmpeg bridge]\n"
           << "    ape              Monkey's Audio (.ape)                    [Read -> TAK/TAKX: FFmpeg bridge]\n"
           << "    shn, mlp, thd    Shorten / Meridian Lossless / TrueHD     [Read -> TAK/TAKX: FFmpeg bridge]\n\n"
           << "  Lossy Audio Codecs:\n"
           << "    qoa              Quite OK Audio (LMS 3.2 bits/sample)     [Read / Write: Built-in Native C++20]\n"
           << "    ulaw, alaw       ITU-T G.711 mu-law / A-law (raw/WAV/AU)  [Read / Write: Built-in Native C++20]\n"
           << "    adpcm            IMA-ADPCM (R/W) & MS-ADPCM (R) in WAV    [Read / Write: Built-in Native C++20]\n"
           << "    mp3              MPEG-1/2 Layer III (LAME VBR/CBR)        [Read / Write: FFmpeg bridge]\n"
           << "    opus             Opus Interactive / Music (.opus)         [Read / Write: FFmpeg bridge]\n"
           << "    ogg, vorbis      Ogg Vorbis (.ogg)                        [Read / Write: FFmpeg bridge]\n"
           << "    aac, m4a         AAC (ADTS .aac or .m4a -oc=aac)          [Read / Write: FFmpeg bridge]\n"
           << "    ac3, eac3        Dolby Digital AC-3 / E-AC-3              [Read / Write: FFmpeg bridge]\n"
           << "    mp2, wma         MPEG Layer II (.mp2) / Windows Media     [Read / Write: FFmpeg bridge]\n";
    }

    static void print_tags(std::ostream &os, const std::map<std::string, std::string> &tags) {
        if (tags.empty()) return;
        os << "Tags:                 " << tags.size() << " item(s)\n";
        for (const auto &[k, v] : tags) {
            std::string const lk = to_lower_ascii(k);
            bool const is_pic = (lk == "metadata_block_picture");
            bool const is_cue = (lk == "metadata_block_cuesheet");
            size_t pos = 0u;
            while (true) {
                size_t const nul = v.find('\0', pos);
                std::string const part = (nul == std::string::npos) ? v.substr(pos) : v.substr(pos, nul - pos);
                if (is_pic) {
                    os << "  " << k << " = <embedded picture: " << part.size() << " byte(s) base64>\n";
                } else if (is_cue) {
                    os << "  " << k << " = <embedded cuesheet: " << part.size() << " byte(s) base64>\n";
                } else {
                    os << "  " << k << " = " << part << "\n";
                }
                if (nul == std::string::npos) break;
                pos = nul + 1u;
            }
        }
    }

    int print_foreign_file_info(const std::string &input_path, AudioFormat in_fmt, std::ostream &os) {
        try {
            if (input_path == "-") {
                std::cerr << "Error: -fi on non-TAK formats requires a seekable file path.\n";
                return 1;
            }
            std::error_code ec;
            uint64_t const fsize = std::filesystem::file_size(input_path, ec);
            if (ec) {
                std::cerr << "Error: cannot open file: " << input_path << "\n";
                return 1;
            }
            if (is_native_readable_format(in_fmt) && in_fmt != AudioFormat::Raw && in_fmt != AudioFormat::Ulaw &&
                in_fmt != AudioFormat::Alaw) {
                auto const bytes = slurp_file_or_stdin(input_path);
                DecodedAudio dec;
                if (in_fmt == AudioFormat::Wav || in_fmt == AudioFormat::Rf64) {
                    dec = read_wav_bytes_any(bytes.data(), bytes.size());
                } else if (in_fmt == AudioFormat::Wave64) {
                    dec = decode_w64_bytes(bytes.data(), bytes.size());
                } else if (in_fmt == AudioFormat::Aiff) {
                    dec = decode_aiff_bytes(bytes.data(), bytes.size());
                } else if (in_fmt == AudioFormat::Caf) {
                    dec = decode_caf_bytes(bytes.data(), bytes.size());
                } else if (in_fmt == AudioFormat::Au) {
                    dec = decode_au_bytes(bytes.data(), bytes.size());
                } else if (in_fmt == AudioFormat::Qoa) {
                    dec = decode_qoa_bytes(bytes.data(), bytes.size());
                } else if (in_fmt == AudioFormat::Flac) {
                    dec = decode_flac_bytes(bytes.data(), bytes.size());
                }
                double const dur = dec.sample_rate > 0u
                                       ? static_cast<double>(dec.num_frames) / static_cast<double>(dec.sample_rate)
                                       : 0.0;
                const char *kind_s = (dec.kind == PcmKind::Float64)   ? "64-bit IEEE float"
                                     : (dec.kind == PcmKind::Float32) ? "32-bit IEEE float"
                                     : (dec.kind == PcmKind::Int32)   ? "32-bit integer PCM"
                                     : (dec.kind == PcmKind::Int24)   ? "24-bit integer PCM"
                                     : (dec.kind == PcmKind::Int16)   ? "16-bit integer PCM"
                                                                      : "8-bit integer PCM";
                os << "Format:               " << format_display_name(in_fmt) << " (native inspector)\n"
                   << "Sample format:        " << kind_s << "\n"
                   << "Audio:                " << dec.sample_rate << " Hz, " << dec.channels << " ch, "
                   << pcm_kind_bits(dec.kind) << "-bit\n"
                   << "Samples:              " << dec.num_frames << " (" << std::fixed << std::setprecision(3) << dur
                   << " s)\n"
                   << "File size:            " << fsize << " bytes\n";
                if (in_fmt != AudioFormat::Flac) {
                    std::ifstream file(path_from_utf8(input_path), std::ios::binary);
                    dec.tags = read_foreign_tags(file).tags;
                }
                print_tags(os, dec.tags);
                return 0;
            }
            ProbedAudioInfo const pr = probe_with_ffprobe(input_path);
            if (!pr.ok) {
                std::cerr << "Error: unable to inspect '" << input_path
                          << "' (ffprobe unavailable or unsupported format).\n";
                return 1;
            }
            os << "Format:               " << format_display_name(in_fmt) << " (codec: " << pr.codec_name << ")\n"
               << "Audio:                " << pr.sample_rate << " Hz, " << pr.channels << " ch";
            if (pr.bits_per_raw_sample > 0)
                os << ", " << pr.bits_per_raw_sample << "-bit";
            else if (!pr.sample_fmt.empty())
                os << " (" << pr.sample_fmt << ")";
            os << "\nFile size:            " << fsize << " bytes\n";
            print_tags(os, read_tags_beside_ffmpeg(input_path, pr).tags);
            return 0;
        } catch (const std::exception &e) {
            std::cerr << "Error: " << e.what() << "\n";
            return 1;
        }
    }

    static bool uses_native_reader(AudioFormat fmt, const TranscodeOptions &opts) {
        if (fmt == AudioFormat::Raw || fmt == AudioFormat::Ulaw || fmt == AudioFormat::Alaw ||
            fmt == AudioFormat::Qoa) {
            return true;
        }
        if (opts.backend == BackendPref::Native && !is_native_readable_format(fmt)) {
            throw std::runtime_error("Format '" + format_display_name(fmt) +
                                     "' requires FFmpeg backend (remove --backend=native)");
        }
        return opts.backend != BackendPref::FFmpeg && is_native_readable_format(fmt);
    }

    // Whether the first bytes of a file named .flac are those of another format. A .flac that is damaged at its start
    // has neither these nor its own marker. An ID3 tag also stands before FLAC, so what follows it decides.
    static bool is_other_format_named_flac(const std::vector<uint8_t> &b) {
        size_t at = 0u;
        if (b.size() >= 10u && std::memcmp(b.data(), "ID3", 3) == 0) {
            at = ((static_cast<size_t>(b[6] & 0x7Fu) << 21) | (static_cast<size_t>(b[7] & 0x7Fu) << 14) |
                  (static_cast<size_t>(b[8] & 0x7Fu) << 7) | static_cast<size_t>(b[9] & 0x7Fu)) +
                 10u + (((b[5] & 0x10u) != 0u) ? 10u : 0u);
            if (at >= b.size()) return false;
        }
        // A FLAC frame begins with FF F8 or FF F9, which AAC may do as well.
        if (b.size() - at >= 2u && b[at] == 0xFFu && (b[at + 1u] & 0xFEu) == 0xF8u) return false;
        AudioFormat const fmt = detect_format_from_magic(b.data() + at, b.size() - at);
        return fmt != AudioFormat::Unknown && fmt != AudioFormat::Flac;
    }

    static bool may_fall_back_to_ffmpeg(AudioFormat fmt, const TranscodeOptions &opts,
                                        const std::vector<uint8_t> &bytes) {
        return opts.backend == BackendPref::Auto && fmt != AudioFormat::Raw && fmt != AudioFormat::Ulaw &&
               fmt != AudioFormat::Alaw && fmt != AudioFormat::Qoa &&
               (fmt != AudioFormat::Flac || is_other_format_named_flac(bytes));
    }

    static DecodedAudio decode_native_bytes(AudioFormat fmt, const std::vector<uint8_t> &bytes,
                                            const TranscodeOptions &opts, bool check_declared_samples = true) {
        switch (fmt) {
        case AudioFormat::Wav:
        case AudioFormat::Rf64:
            return read_wav_bytes_any(bytes.data(), bytes.size());
        case AudioFormat::Wave64:
            return decode_w64_bytes(bytes.data(), bytes.size());
        case AudioFormat::Aiff:
            return decode_aiff_bytes(bytes.data(), bytes.size());
        case AudioFormat::Caf:
            return decode_caf_bytes(bytes.data(), bytes.size());
        case AudioFormat::Au:
            return decode_au_bytes(bytes.data(), bytes.size());
        case AudioFormat::Raw:
        case AudioFormat::Ulaw:
        case AudioFormat::Alaw: {
            if (!opts.raw_spec.valid) {
                throw std::runtime_error(
                    "Headerless raw/G.711 input requires --raw=<sr>:<ch>:<fmt> (e.g. --raw=44100:2:ulaw)");
            }
            RawAudioSpec rspec = opts.raw_spec;
            if (fmt == AudioFormat::Ulaw) {
                rspec.is_ulaw = true;
                rspec.bits_per_sample = 8;
            }
            if (fmt == AudioFormat::Alaw) {
                rspec.is_alaw = true;
                rspec.bits_per_sample = 8;
            }
            return decode_raw_bytes(bytes.data(), bytes.size(), rspec);
        }
        case AudioFormat::Qoa:
            return decode_qoa_bytes(bytes.data(), bytes.size());
        case AudioFormat::Flac:
            return decode_flac_bytes(bytes.data(), bytes.size(), nullptr, 0u, check_declared_samples);
        default:
            throw std::runtime_error("Format '" + format_display_name(fmt) + "' has no built-in reader");
        }
    }

    // Converts the samples to what the target can hold, or throws when that needs --pcm-bits.
    static void convert_for_target(DecodedAudio &dec, const TranscodeOptions &opts) {
        if (opts.target_pcm_bits != 0) {
            convert_pcm_bits_in_place(dec, opts.target_pcm_bits);
        } else if (opts.target_is_tak233) {
            if (!opts.target_is_lossy_tak &&
                (dec.kind == PcmKind::Int32 || dec.kind == PcmKind::Float32 || dec.kind == PcmKind::Float64)) {
                throw std::runtime_error(
                    "Input sample format is 32/64-bit, while TAK 2.3.3 lossless supports 8/16/24-bit integer "
                    "PCM; "
                    "use -x (.takx) for bit-exact 32/64-bit lossless, or specify --pcm-bits=24 or -lossy");
            }
            if (opts.target_is_lossy_tak && dec.kind == PcmKind::Float64) {
                // Convert Float64 -> Float32 for TAK 2.3.3 -lossy reader
                std::vector<uint8_t> f32(static_cast<size_t>(dec.num_frames) * dec.channels * 4u);
                for (size_t i = 0; i < static_cast<size_t>(dec.num_frames) * dec.channels; ++i) {
                    double const d = std::bit_cast<double>(rd_le64(dec.wav_pcm.data() + i * 8u));
                    float const f = std::isfinite(d) ? static_cast<float>(d) : 0.0f;
                    wr_le32(f32.data() + i * 4u, std::bit_cast<uint32_t>(f));
                }
                dec.kind = PcmKind::Float32;
                dec.wav_pcm = std::move(f32);
            }
        }
    }

    // Cuts a file after its first 64 KiB and changes the lengths in its header so that the built-in reader takes the
    // piece for a complete file. The readers of the other containers accept a file that ends early.
    static std::vector<uint8_t> read_start_as_file(const std::string &path, AudioFormat fmt) {
        std::vector<uint8_t> b(64u << 10);
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs) throw std::runtime_error("Cannot open input audio file: " + path);
        ifs.read(reinterpret_cast<char *>(b.data()), static_cast<std::streamsize>(b.size()));
        b.resize(static_cast<size_t>(ifs.gcount()));
        if (fmt == AudioFormat::Flac && b.size() > 42u && std::memcmp(b.data(), "fLaC", 4) == 0 && b[4] == 0u) {
            b.resize(42u); // the marker and STREAMINFO
            b[4] = 0x80u;
            std::fill(b.begin() + 26, b.end(), uint8_t{0}); // MD5 of the audio
        } else if (fmt == AudioFormat::Qoa && b.size() > 16u) {
            wr_be32(b.data() + 4u, rd_be16(b.data() + 12u)); // as many samples as the first frame has
        } else if ((fmt == AudioFormat::Wav || fmt == AudioFormat::Rf64) && b.size() > 12u) {
            if (std::memcmp(b.data(), "RF64", 4) == 0) std::memcpy(b.data(), "RIFF", 4);
        } else if (fmt == AudioFormat::Aiff) {
            for (size_t pos = 12u; pos + 8u <= b.size();) {
                uint64_t const len = rd_be32(b.data() + pos + 4u);
                size_t const left = b.size() - pos - 8u;
                if (len > left) {
                    if (std::memcmp(b.data() + pos, "SSND", 4) == 0) {
                        wr_be32(b.data() + pos + 4u, static_cast<uint32_t>(left));
                    }
                    break;
                }
                pos += 8u + static_cast<size_t>(len + (len & 1u));
            }
        }
        return b;
    }

    std::string convert_start_to_wav(const std::string &input_path, const TranscodeOptions &opts) {
        AudioFormat fmt =
            opts.in_format_hint.empty() ? detect_format_from_path(input_path) : parse_format_name(opts.in_format_hint);
        if (opts.raw_spec.valid && fmt == AudioFormat::Unknown) fmt = AudioFormat::Raw;

        DecodedAudio dec;
        bool have_format = false;
        if (uses_native_reader(fmt, opts)) {
            try {
                auto const start = read_start_as_file(input_path, fmt);
                dec = decode_native_bytes(fmt, start, opts, /*check_declared_samples=*/false);
                if (fmt == AudioFormat::Flac && start.size() == 42u && (rd_be64(start.data() + 18u) << 28) != 0u) {
                    dec.num_frames = 1u; // STREAMINFO counts samples; take one, which is silent
                    dec.wav_pcm.resize(static_cast<size_t>(dec.channels) * (pcm_kind_bits(dec.kind) / 8u));
                }
                have_format = dec.num_frames > 0u;
            } catch (const std::exception &) {
                have_format = false;
            }
            if (!have_format) {
                // Empty, damaged, or with so much before the audio that the start does not reach it.
                auto const bytes = slurp_file_or_stdin(input_path);
                try {
                    dec = decode_native_bytes(fmt, bytes, opts);
                    have_format = true;
                } catch (const std::exception &) {
                    if (!may_fall_back_to_ffmpeg(fmt, opts, bytes)) throw;
                }
            }
        }
        if (have_format) {
            dec.num_frames = std::min<uint64_t>(dec.num_frames, 1u);
            dec.wav_pcm.resize(static_cast<size_t>(dec.num_frames) * dec.channels * (pcm_kind_bits(dec.kind) / 8u));
            convert_for_target(dec, opts);
        } else {
            dec = probe_ffmpeg_output(input_path, fmt, opts);
        }
        std::ostringstream wav;
        write_canonical_wav_stream(wav, dec, false);
        return std::move(wav).str();
    }

    std::map<std::string, std::string> read_wav_tags(const std::string &input_path, const TranscodeOptions &opts) {
        std::map<std::string, std::string> out;
        std::ifstream file(path_from_utf8(input_path), std::ios::binary);
        if (opts.copy_tags) take_foreign_tags(read_foreign_tags(file), input_path, opts, out);
        return out;
    }

    // Names the pictures that are too large to be stored.
    static void warn_about_dropped_pictures(const std::string &input_path, const DecodedAudio &dec,
                                            const TranscodeOptions &opts) {
        if (!opts.copy_tags || dec.dropped_picture_sizes.empty()) return;
        std::ostringstream wmsg;
        wmsg << "Warning: " << dec.dropped_picture_sizes.size() << " embedded picture(s) in '" << input_path
             << "' not stored (size: ";
        for (size_t wi = 0; wi < dec.dropped_picture_sizes.size(); ++wi) {
            if (wi > 0u) wmsg << ", ";
            wmsg << dec.dropped_picture_sizes[wi] << " bytes";
        }
        wmsg << "); the pictures of one file may take up 12 MiB together.";
        emit_warning(opts, wmsg.str());
    }

    void decode_foreign_to_wav(const std::string &input_path, const TranscodeOptions &opts, TempWavGuard &temp_wav_out,
                               std::string &effective_wav_path_out, bool &is_original_wav_out,
                               std::map<std::string, std::string> &extracted_tags_out) {
        extracted_tags_out.clear();
        is_original_wav_out = false;

        if (input_path != "-" && opts.in_format_hint.empty() && !opts.raw_spec.valid && opts.target_pcm_bits == 0 &&
            is_standard_uncompressed_wav_file(input_path)) {
            effective_wav_path_out = input_path;
            is_original_wav_out = true;
            extracted_tags_out = read_wav_tags(input_path, opts);
            return;
        }

        AudioFormat in_fmt =
            opts.in_format_hint.empty() ? detect_format_from_path(input_path) : parse_format_name(opts.in_format_hint);
        if (opts.raw_spec.valid && in_fmt == AudioFormat::Unknown) {
            in_fmt = AudioFormat::Raw;
        }

        temp_wav_out.path = make_unique_temp_path("_in.wav");
        effective_wav_path_out = temp_wav_out.path;

        // Peek magic bytes if format is unknown or input is stdin
        std::vector<uint8_t> preloaded;
        bool have_preloaded = false;
        if (in_fmt == AudioFormat::Unknown || input_path == "-" ||
            (opts.backend != BackendPref::FFmpeg && is_native_readable_format(in_fmt))) {
            if (input_path == "-" || in_fmt == AudioFormat::Unknown) {
                preloaded = slurp_file_or_stdin(input_path);
                have_preloaded = true;
                if (in_fmt == AudioFormat::Unknown) {
                    in_fmt = detect_format_from_magic(preloaded.data(), preloaded.size());
                }
            }
        }

        if (uses_native_reader(in_fmt, opts)) {
            if (!have_preloaded) {
                preloaded = slurp_file_or_stdin(input_path);
            }
            // A misnamed .wav or .flac may hold a format that only FFmpeg reads (e.g. MP3-in-WAV).
            DecodedAudio dec;
            bool fallback_ffmpeg = false;
            try {
                dec = decode_native_bytes(in_fmt, preloaded, opts);
            } catch (const std::exception &) {
                if (opts.cancel != nullptr && opts.cancel->load(std::memory_order_relaxed)) throw;
                if (input_path == "-" || !may_fall_back_to_ffmpeg(in_fmt, opts, preloaded)) throw;
                fallback_ffmpeg = true;
            }

            if (!fallback_ffmpeg) {
                if (!dec.warning.empty()) emit_warning(opts, "Warning: '" + input_path + "': " + dec.warning + ".");
                warn_about_dropped_pictures(input_path, dec, opts);
                if (opts.copy_tags) extracted_tags_out = dec.tags;
                if (opts.copy_tags && (in_fmt == AudioFormat::Wav || in_fmt == AudioFormat::Rf64 ||
                                       in_fmt == AudioFormat::Aiff || in_fmt == AudioFormat::Caf)) {
                    std::ifstream file;
                    std::istringstream piped;
                    if (input_path == "-") {
                        piped.str(std::string(preloaded.begin(), preloaded.end()));
                    } else {
                        file.open(path_from_utf8(input_path), std::ios::binary);
                    }
                    std::istream &is = input_path == "-" ? static_cast<std::istream &>(piped) : file;
                    take_foreign_tags(read_foreign_tags(is), input_path, opts, extracted_tags_out);
                }
                convert_for_target(dec, opts);
                write_canonical_wav_file(temp_wav_out.path, dec);
                return;
            }
        }

        if (have_preloaded && input_path == "-") {
            TempWavGuard stg;
            std::string ext = default_extension_for_format(in_fmt);
            if (ext.empty()) ext = ".bin";
            stg.path = make_unique_temp_path("_stdin_pre" + ext);
            {
                std::ofstream ofs(stg.path, std::ios::binary | std::ios::trunc);
                if (!ofs) throw std::runtime_error("Cannot stage preloaded stdin stream");
                if (!preloaded.empty()) {
                    ofs.write(reinterpret_cast<const char *>(preloaded.data()),
                              static_cast<std::streamsize>(preloaded.size()));
                }
            }
            ffmpeg_decode_to_wav(stg.path, in_fmt, opts, temp_wav_out.path, extracted_tags_out);
            return;
        }

        ffmpeg_decode_to_wav(input_path, in_fmt, opts, temp_wav_out.path, extracted_tags_out);
    }

    static takx::Md5 pcm_md5(const DecodedAudio &a) {
        takx::Md5 md5;
        if (!a.wav_pcm.empty()) md5.update(a.wav_pcm.data(), a.wav_pcm.size());
        md5.finalize();
        return md5;
    }

    static WavSamples describe_samples(const DecodedAudio &dec) {
        WavSamples out;
        out.format.valid = true;
        out.format.sample_rate = dec.sample_rate;
        out.format.channels = dec.channels;
        out.format.bits_per_sample = static_cast<uint16_t>(pcm_kind_bits(dec.kind));
        out.format.is_float = dec.kind == PcmKind::Float32 || dec.kind == PcmKind::Float64;
        out.frames = dec.num_frames;
        out.md5 = pcm_md5(dec).to_hex();
        return out;
    }

    WavSamples read_wav_samples(const std::string &input_path) {
        auto const bytes = slurp_file_or_stdin(input_path);
        return describe_samples(read_wav_bytes_any(bytes.data(), bytes.size()));
    }

    WavSamples read_flac_samples(const std::string &input_path, const TranscodeOptions &opts,
                                 std::map<std::string, std::string> &extracted_tags_out) {
        auto const bytes = slurp_file_or_stdin(input_path);
        DecodedAudio dec =
            decode_flac_bytes(bytes.data(), bytes.size(), opts.cancel, 0u, /*check_declared_samples=*/true);
        if (!dec.warning.empty()) throw std::runtime_error(dec.warning);
        warn_about_dropped_pictures(input_path, dec, opts);
        extracted_tags_out.clear();
        if (opts.copy_tags) extracted_tags_out = std::move(dec.tags);
        return describe_samples(dec);
    }

    void write_flac_with_tags(const std::string &input_path, const std::string &output_path,
                              const std::map<std::string, std::string> &tags) {
        std::ifstream is(path_from_utf8(input_path), std::ios::binary);
        std::ofstream os(path_from_utf8(output_path), std::ios::binary | std::ios::trunc);
        if (!is || !os) throw std::runtime_error("cannot open " + (is ? output_path : input_path));
        copy_flac_with_tags(is, os, tags);
        os.close();
        if (!os) throw std::runtime_error("cannot write " + output_path);
    }

    // Opens an uncompressed WAV file at its first sample, and reads its format and number of samples. `to_end` counts
    // those up to the end of the file. `is_short`: the header gives more. `misfits`: it gives another size of a sample.
    static std::ifstream open_wav_samples(const std::string &path, AudioStreamHeader &format, uint64_t &to_end,
                                          bool &is_short, bool &misfits) {
        if (!probe_pcm_container_header(path, AudioFormat::Wav, format)) {
            throw std::runtime_error("no uncompressed WAV file: " + path);
        }
        std::ifstream file(path_from_utf8(path), std::ios::binary);
        file.seekg(0, std::ios::end);
        std::streamoff const end = file.tellg();
        uint8_t head[24]{};
        file.seekg(0);
        file.read(reinterpret_cast<char *>(head), 4);
        bool const is_rf64 = std::memcmp(head, "RF64", 4) == 0;
        uint64_t const frame = static_cast<uint64_t>(format.channels) * format.bits_per_sample / 8u;
        std::streamoff at = 12;
        std::optional<uint64_t> ds64_size;
        for (;;) {
            file.seekg(at);
            file.read(reinterpret_cast<char *>(head), 8);
            if (!file) throw std::runtime_error("no audio in " + path);
            uint64_t size = rd_le32(head + 4u);
            at += 8;
            if (std::memcmp(head, "data", 4) == 0) {
                // A program that wrote to a stream did not know the length.
                if (size == 0xFFFFFFFFu) size = ds64_size.value_or(static_cast<uint64_t>(end - at));
                to_end = static_cast<uint64_t>(end - at) / frame;
                format.frames = std::min(size / frame, to_end);
                is_short = size > static_cast<uint64_t>(end - at);
                return file;
            }
            if (is_rf64 && std::memcmp(head, "ds64", 4) == 0 && size >= 28u) {
                file.read(reinterpret_cast<char *>(head), 16);
                ds64_size = rd_le64(head + 8u);
            } else if (std::memcmp(head, "fmt ", 4) == 0) {
                file.read(reinterpret_cast<char *>(head), 16);
                misfits = rd_le16(head + 12u) != frame;
            }
            at += static_cast<std::streamoff>(size + (size & 1u));
        }
    }

    static PcmKind pcm_kind_of(const AudioStreamHeader &format) {
        if (format.is_float) return format.bits_per_sample == 64u ? PcmKind::Float64 : PcmKind::Float32;
        return format.bits_per_sample == 8u    ? PcmKind::Int8
               : format.bits_per_sample == 16u ? PcmKind::Int16
               : format.bits_per_sample == 24u ? PcmKind::Int24
                                               : PcmKind::Int32;
    }

    WavDifference compare_wav_samples(const std::string &path_a, const std::string &path_b,
                                      const std::atomic<bool> *cancel, const WavEncoding *a_is, bool a_to_end,
                                      uint64_t most) {
        WavDifference d;
        uint64_t to_end_a = 0;
        uint64_t to_end_b = 0;
        bool b_is_short = false;
        bool b_misfits = false;
        std::ifstream a = open_wav_samples(path_a, d.a, to_end_a, d.a_is_short, d.a_misfits);
        std::ifstream b = open_wav_samples(path_b, d.b, to_end_b, b_is_short, b_misfits);
        if (a_to_end) d.a_is_short = false;
        d.a_goes_on = d.a.frames != d.b.frames && to_end_a == d.b.frames;
        if (a_to_end && d.a_goes_on) d.a.frames = to_end_a;
        if (a_is != nullptr && d.b.is_float) {
            throw std::runtime_error("cannot compare " + path_a + " with " + path_b);
        }
        AudioStreamHeader format_a = d.a;
        if (a_is != nullptr) {
            format_a.channels = d.b.channels;
            format_a.bits_per_sample = a_is->bits;
            format_a.is_float = a_is->is_float;
        }
        size_t const frame_a = static_cast<size_t>(format_a.channels) * format_a.bits_per_sample / 8u;
        size_t const frame_b = static_cast<size_t>(d.b.channels) * d.b.bits_per_sample / 8u;
        size_t const frame = a_is != nullptr ? frame_b : frame_a;
        uint64_t const bytes_a = d.a.frames * d.a.channels * (d.a.bits_per_sample / 8u);
        uint64_t const frames =
            a_is != nullptr ? std::min(bytes_a / frame_a, d.b.frames) : std::min(bytes_a, d.b.frames * frame_b) / frame;
        size_t const at_once = 65536u / std::max(frame_a, frame_b);
        DecodedAudio samples;
        samples.channels = format_a.channels;
        std::vector<uint8_t> &buf_a = samples.wav_pcm;
        std::vector<uint8_t> buf_b(at_once * frame);
        for (uint64_t at = 0; at < frames && (most == 0u || d.spread < most);) {
            if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) throw std::runtime_error("interrupted");
            size_t const n = static_cast<size_t>(std::min<uint64_t>(at_once, frames - at));
            buf_a.resize(n * frame_a);
            a.read(reinterpret_cast<char *>(buf_a.data()), static_cast<std::streamsize>(n * frame_a));
            b.read(reinterpret_cast<char *>(buf_b.data()), static_cast<std::streamsize>(n * frame));
            if (!a || !b) throw std::runtime_error("cannot read " + (a ? path_b : path_a));
            if (a_is != nullptr) {
                samples.kind = pcm_kind_of(format_a);
                samples.num_frames = n;
                convert_pcm_bits_in_place(samples, d.b.bits_per_sample);
            }
            if (std::memcmp(buf_a.data(), buf_b.data(), n * frame) != 0) {
                for (size_t i = 0; i < n; ++i) {
                    if (std::memcmp(buf_a.data() + i * frame, buf_b.data() + i * frame, frame) == 0) continue;
                    if (d.frames++ == 0u) d.first = at + i;
                    d.last = at + i;
                }
                d.spread = d.frames == 0u ? 0u : (d.last - d.first + 1u) * frame_a;
            }
            for (size_t i = 1; a_is != nullptr && i < n; ++i) {
                uint8_t const *const now = buf_b.data() + i * frame;
                d.same +=
                    std::memcmp(now, now - frame, frame) != 0 && std::memcmp(now, buf_a.data() + i * frame, frame) == 0;
            }
            at += n;
        }
        return d;
    }

    // Decodes the file that was just written and throws unless it holds the audio of `dec`. Hashes and frees that audio
    // first, so that two decoded copies are never in memory together.
    static void verify_written_audio(const std::string &path, AudioFormat fmt, DecodedAudio &dec,
                                     const std::atomic<bool> *cancel, std::string *file_md5_out = nullptr) {
        auto const expected = pcm_md5(dec).digest();
        size_t const expected_bytes = dec.wav_pcm.size();
        dec.wav_pcm = std::vector<uint8_t>();
        auto const bytes = slurp_file_or_stdin(path);
        DecodedAudio const back =
            (fmt == AudioFormat::Flac)
                ? decode_flac_bytes(bytes.data(), bytes.size(), cancel, expected_bytes, /*check_declared_samples=*/true)
                : read_wav_bytes_any(bytes.data(), bytes.size());
        if (back.kind != dec.kind || back.channels != dec.channels || back.sample_rate != dec.sample_rate ||
            back.num_frames != dec.num_frames || pcm_md5(back).digest() != expected) {
            throw std::runtime_error("the written file does not decode to the same audio");
        }
        if (file_md5_out != nullptr) {
            takx::Md5 file_md5;
            if (!bytes.empty()) file_md5.update(bytes.data(), bytes.size());
            file_md5.finalize();
            *file_md5_out = file_md5.to_hex();
        }
    }

    uint64_t widest_pcm_bytes(uint64_t values, int source_bits, int target_pcm_bits) noexcept {
        return values * static_cast<uint64_t>((std::max(source_bits, target_pcm_bits) + 7) / 8);
    }

    void verify_flac_file(const std::string &input_path, const std::atomic<bool> *cancel) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
            throw std::runtime_error("interrupted");
        }
        std::ifstream ifs(path_from_utf8(input_path), std::ios::binary);
        if (!ifs) throw std::runtime_error("Cannot open input audio file: " + input_path);
        std::vector<uint8_t> bytes;
        std::error_code ec;
        uintmax_t const fsize = std::filesystem::file_size(path_from_utf8(input_path), ec);
        if (!ec && fsize > 0u && fsize <= static_cast<uintmax_t>(std::numeric_limits<size_t>::max())) {
            bytes.reserve(static_cast<size_t>(fsize));
        }
        std::vector<uint8_t> chunk(1u << 20);
        while (ifs) {
            if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) {
                throw std::runtime_error("interrupted");
            }
            ifs.read(reinterpret_cast<char *>(chunk.data()), static_cast<std::streamsize>(chunk.size()));
            auto const got = static_cast<size_t>(ifs.gcount());
            if (got > 0u) bytes.insert(bytes.end(), chunk.data(), chunk.data() + got);
        }
        if (!ifs.eof()) throw std::runtime_error("Failed reading input audio file: " + input_path);
        DecodedAudio const dec =
            decode_flac_bytes(bytes.data(), bytes.size(), cancel, 0u, /*check_declared_samples=*/true);
        if (dec.num_frames == 0u) throw std::runtime_error("FLAC stream contains no audio frames");
    }

    bool probe_native_header(const std::string &input_path, AudioFormat fmt, AudioStreamHeader &out) {
        out = AudioStreamHeader{};
        if (fmt == AudioFormat::Flac) return probe_flac_header(input_path, out);
        if (fmt == AudioFormat::Wav || fmt == AudioFormat::Rf64 || fmt == AudioFormat::Wave64 ||
            fmt == AudioFormat::Aiff || fmt == AudioFormat::Caf || fmt == AudioFormat::Au) {
            return probe_pcm_container_header(input_path, fmt, out);
        }
        return false;
    }

    void encode_wav_to_foreign(const std::string &wav_in_path, const std::string &output_path, AudioFormat out_fmt,
                               const TranscodeOptions &opts, const std::map<std::string, std::string> &tags) {
        if (out_fmt == AudioFormat::Unknown) {
            out_fmt = opts.out_format_hint.empty() ? detect_format_from_path(output_path)
                                                   : parse_format_name(opts.out_format_hint);
        }
        if (out_fmt == AudioFormat::Unknown && !opts.out_codec.empty()) {
            out_fmt = parse_format_name(opts.out_codec);
        }
        if (out_fmt == AudioFormat::Unknown) {
            throw std::runtime_error("Cannot determine output audio format for '" + output_path +
                                     "' (specify an extension or -f=<format>)");
        }

        bool use_native = false;
        if (out_fmt == AudioFormat::Raw || out_fmt == AudioFormat::Ulaw || out_fmt == AudioFormat::Alaw ||
            out_fmt == AudioFormat::Qoa) {
            use_native = true;
        } else if (opts.backend == BackendPref::Native) {
            if (!is_native_writable_format(out_fmt, opts.out_codec)) {
                throw std::runtime_error("Output format '" + format_display_name(out_fmt) + "' with codec '" +
                                         opts.out_codec + "' requires FFmpeg backend (remove --backend=native)");
            }
            use_native = true;
        } else if (opts.backend == BackendPref::Auto && is_native_writable_format(out_fmt, opts.out_codec)) {
            use_native = true;
        }

        if (use_native) {
            DecodedAudio dec;
            {
                auto const wav_bytes = slurp_file_or_stdin(wav_in_path);
                dec = read_wav_bytes_any(wav_bytes.data(), wav_bytes.size());
            }
            if (opts.target_pcm_bits != 0) {
                convert_pcm_bits_in_place(dec, opts.target_pcm_bits);
            }

            auto write_to_stream = [&](std::ostream &os) {
                switch (out_fmt) {
                case AudioFormat::Wav:
                case AudioFormat::Rf64: {
                    std::string const oc = to_lower_ascii(opts.out_codec);
                    if (oc.empty() || oc == "pcm") {
                        write_canonical_wav_stream(os, dec, out_fmt == AudioFormat::Rf64);
                    } else {
                        write_compressed_wav_stream(os, dec, oc);
                    }
                    break;
                }
                case AudioFormat::Wave64:
                    write_w64_stream(os, dec);
                    break;
                case AudioFormat::Aiff: {
                    std::string const lpath = to_lower_ascii(output_path);
                    bool const force_aifc = (lpath.size() >= 5u && lpath.substr(lpath.size() - 5u) == ".aifc") ||
                                            to_lower_ascii(opts.out_format_hint) == "aifc";
                    write_aiff_stream(os, dec, opts.out_codec, force_aifc);
                    break;
                }
                case AudioFormat::Caf:
                    write_caf_stream(os, dec, opts.out_codec);
                    break;
                case AudioFormat::Au:
                    write_au_stream(os, dec, opts.out_codec);
                    break;
                case AudioFormat::Raw:
                case AudioFormat::Ulaw:
                case AudioFormat::Alaw:
                    write_raw_stream(os, dec, opts.raw_spec, out_fmt);
                    break;
                case AudioFormat::Qoa:
                    write_qoa_stream(os, dec);
                    break;
                case AudioFormat::Flac:
                    write_flac_stream(os, dec, opts.preset,
                                      opts.copy_tags ? tags : std::map<std::string, std::string>{}, opts.cancel,
                                      opts.progress);
                    break;
                default:
                    throw std::runtime_error("Internal error: unhandled native output format");
                }
            };

            if (output_path == "-") {
#ifdef _WIN32
                (void)_setmode(_fileno(stdout), _O_BINARY);
#endif
                write_to_stream(std::cout);
                std::cout.flush();
            } else {
                static std::atomic<uint64_t> tmp_seq{0};
                std::string const tmp_path =
                    output_path + ".takio_tmp_" + std::to_string(++tmp_seq) + "_" +
                    std::to_string(static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()));
                struct NativeOutGuard {
                    std::filesystem::path path; // made here: later there may be no memory for it
                    bool committed = false;
                    ~NativeOutGuard() noexcept {
                        if (!committed && !path.empty()) {
                            std::error_code ec;
                            std::filesystem::remove(path, ec);
                        }
                    }
                } guard{tmp_path, false};
                {
                    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
                    if (!ofs) throw std::runtime_error("Cannot create output audio file: " + output_path);
                    write_to_stream(ofs);
                    ofs.flush();
                    if (!ofs) throw std::runtime_error("Failed writing output audio file: " + output_path);
                }
                if (opts.verify_output && (out_fmt == AudioFormat::Flac || out_fmt == AudioFormat::Wav)) {
                    verify_written_audio(tmp_path, out_fmt, dec, opts.cancel, opts.output_md5_out);
                }
                std::error_code ec;
                std::filesystem::rename(tmp_path, output_path, ec);
                if (ec) {
                    throw std::runtime_error("Failed to finalize output audio file '" + output_path +
                                             "': " + ec.message());
                }
                guard.committed = true;
            }
            return;
        }

        // If target_pcm_bits was requested for an FFmpeg-encoded format, pre-convert temp WAV cleanly
        TempWavGuard conv_tmp;
        std::string eff_wav = wav_in_path;
        if (opts.target_pcm_bits != 0) {
            auto const wav_bytes = slurp_file_or_stdin(wav_in_path);
            DecodedAudio dec = read_wav_bytes_any(wav_bytes.data(), wav_bytes.size());
            convert_pcm_bits_in_place(dec, opts.target_pcm_bits);
            conv_tmp.path = make_unique_temp_path("_conv.wav");
            write_canonical_wav_file(conv_tmp.path, dec);
            eff_wav = conv_tmp.path;
        }
        ffmpeg_encode_from_wav(eff_wav, output_path, out_fmt, opts, tags);
    }

} // namespace takio
