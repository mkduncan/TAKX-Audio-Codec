// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/cli/takc.cpp
#include "takc_cli.hpp"
#include <clocale>
#include <memory>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace {
    struct ConsoleCpGuard {
        UINT prev_cp = 0;
        ConsoleCpGuard() noexcept {
            prev_cp = GetConsoleOutputCP();
            if (prev_cp != 0 && prev_cp != CP_UTF8) {
                SetConsoleOutputCP(CP_UTF8);
            }
        }
        ~ConsoleCpGuard() {
            if (prev_cp != 0 && prev_cp != CP_UTF8) {
                SetConsoleOutputCP(prev_cp);
            }
        }
        ConsoleCpGuard(const ConsoleCpGuard &) = delete;
        ConsoleCpGuard &operator=(const ConsoleCpGuard &) = delete;
    };
} // namespace
#else
#include <unistd.h>
#endif

using namespace takdecomp;
using namespace takc_cli;

static void print_version() {
    std::cout << "TAKC 2.3.3 / TAK-X " << takx::kFormatVersionString << " (TAKX Audio Codec " << takx::kVersionString
              << ")\n"
              << "TAKX Audio Codec " << takx::kVersionString << ", " << (sizeof(void *) * 8) << " bit\n";
}

static void print_help(const char *prog_name) {
    std::cout
        << "TAKX Audio Codec " << takx::kVersionString << " (TAKC 2.3.3 Compat + TAK-X " << takx::kFormatVersionString
        << " & Multi-Format Transcoder)\n"
        << "\n"
        << "Usage: " << prog_name << " [options] <input|folder|-> [output|out_folder|-]\n"
        << "\n"
        << "Core Mode & Codec Options:\n"
        << "  -e                Encode mode (default for WAV/FLAC/WV/ALAC/MP3/Opus/AIFF/W64/CAF/AU/QOA/etc.;\n"
        << "                    when <input> is a folder, recursively encodes, verifies, and skips up-to-date "
           "outputs)\n"
        << "  -d                Decode mode (default for .tak/.takx; auto-restores via adjacent .takc/.takxc;\n"
        << "                    when <input> is a folder, recursively converts back to .wav, or .flac with -f=flac)\n"
        << "                    Note: .tak <-> .takx cross-codec transcoding runs automatically when specified!\n"
        << "  -t                Test mode: decode and verify, write no audio (supports folder input)\n"
        << "  --verify          Verify a file or recursively verify a folder of .tak/.takx files\n"
        << "                    (CRC-32 + MD5; names damaged files on stderr, prints summary, exits 0 or 1)\n"
        << "  --source <dir>    With --verify and a converted folder: check the recorded originals in <dir>\n"
        << "                    against the record, and show how to restore damaged ones from the copy\n"
        << "  --record          With --source: compare the originals that takc 2.14.0 or older converted with\n"
        << "                    their copies, and record those that are the same. Converts nothing\n"
        << "  --restore         With --source: put damaged originals back from their copies, if they are proven\n"
        << "                    to be the same. Keeps each damaged file as <name>.damaged. Add --dry-run to\n"
        << "                    see what it would do\n"
        << "  -tak, --tak, --compat, --format=tak   Use original TAK 2.3.3 compatible format (.tak / .takc)\n"
        << "  -x, -takx, --takx, --format=takx      Use TAK-X " << takx::kFormatVersionString
        << " (.takx / .takxc): bit-exact 8/16/24/32-bit int\n"
        << "                    & 32/64-bit IEEE float, 1..32 ch, 1..768 kHz, companded PARCOR + AVX2 NLMS + LTP + "
           "OMP,\n"
        << "                    3-step stereo lifting, causal/cross-channel 8-ctx rANS, parallel decode, 64-bit seek\n"
        << "  --no-pitch / --no-sparse / --no-nlms / --no-adaptive-frames   Disable individual TAK-X stages\n"
        << "\n"
        << "Multi-Format Lossless & Lossy Codec Options:\n"
        << "  --formats         List all supported lossless and lossy audio formats & containers\n"
        << "  -f=FMT, --out-format=FMT   Explicit output format (wav, rf64, w64, aiff, aifc, caf, au, raw,\n"
        << "                             flac, wv, alac, m4a, tta, qoa, mp3, opus, ogg, aac, ac3, eac3, mp2, wma, "
           "ulaw, alaw)\n"
        << "  --in-format=FMT            Explicit input format hint (useful for stdin '-' or extensionless files)\n"
        << "  -oc=CODEC, --out-codec=C   Explicit output sub-codec (e.g. aac or alac for .m4a; ulaw/alaw/adpcm for "
           ".wav)\n"
        << "  -b=RATE, --bitrate=RATE    Target lossy output bitrate (e.g. 128k, 192k, 256k, 320k)\n"
        << "  -V=Q, --vbr=Q              Target lossy VBR quality (0..9 for MP3 LAME, 0..10 for Vorbis)\n"
        << "  --raw=SR:CH:FMT            Headerless raw PCM/float spec (e.g. 44100:2:s16le, 48000:2:f32be)\n"
        << "  --pcm-bits=N               Convert decoded/encoded integer PCM width (8, 16, 24, or 32)\n"
        << "  --backend=MODE             Transcode backend: auto (default: built-in native first, FFmpeg fallback),\n"
        << "                             native (100% built-in C++20 only), or ffmpeg\n"
        << "  --no-tags                  Do not copy metadata tags across formats\n"
        << "\n"
        << "Compression, Verification & Archival Options:\n"
        << "  -md5              Encode: store and print PCM MD5. Decode/test: verify stored MD5 for .tak\n"
           "                    (.takx always verifies stored MD5 on full decode/test)\n"
        << "  -overwrite        Silently overwrite destination file(s)\n"
        << "  -q, -silent       Suppress progress output\n"
        << "  -p#               Compression preset (0-4 with optional e/m, -pMax, or -p5; default -p2)\n"
        // PRESET_GUIDE_START: written by tools/bench_presets.py
        << "                    As .takx, against FLAC -8, one thread, on Windows / Linux:\n"
        << "                           for              size    encodes        decodes\n"
        << "                    -p0    fastest          -1.2%   4.66x / 1.77x  0.79x / 0.83x\n"
        << "                    -p1    large libraries  -3.5%   0.42x / 0.14x  0.55x / 0.56x\n"
        << "                    -p2    everyday use     -4.6%   0.12x / 0.04x  0.39x / 0.42x\n"
        << "                    -p3    smaller files    -5.3%   0.06x / 0.02x  0.27x / 0.26x\n"
        << "                    -p4    archives         -5.4%   0.03x / 0.01x  0.23x / 0.24x\n"
        << "                    -p4m   smallest files   -5.7%   0.02x / 0.01x  0.24x / 0.23x\n"
        << "                    (measured in run 53251771296 of GitHub Actions; see \"Choosing a Preset\" in README.md)\n"
        // PRESET_GUIDE_END
        << "  -lossy[#]         Optional psychoacoustic lossy mode (0=Compact .. 5=Audiophile, default 3)\n"
        << "                    Supported in both TAK 2.3.3 (.tak) and TAK-X (.takx); off (lossless) unless specified\n"
        << "  -c[=path]         Hybrid mode: with -lossy, write .takc/.takxc correction file for bit-exact\n"
        << "                    lossless restoration; on decode/test/fi, require or specify correction file\n"
        << "  -noc              Ignore adjacent .takc/.takxc correction file on decode/test/fi (standalone lossy)\n"
        << "  -st[=N]           Write CRC-24 SeekTable (0x02) + 2s periodic frame info (every N frames, def 4)\n"
        << "  --seek=S[:E]      Sample-accurate seek decode (samples, or seconds with 's' suffix, e.g. 1.5s:3s)\n"
        << "  --recover         Recover damaged .takx files: skip CRC-failed frames, write silence, report losses\n"
        << "  -ex, --exhaustive-entropy  Use globally exhaustive entropy-mode DP search (1..max_lpc_mode)\n"
        << "  --max-entropy-mode=M       Limit maximum entropy mode index (1..50, default 50)\n"
        << "  -dcl=W, --decode-cost=W    Decoder-complexity penalty weight (bits per tap per 1024 samples)\n"
        << "  --max-decode-taps=N        Hard ceiling on predictor order (0=preset default, or 4..256)\n"
        << "  --strict-archival          Fail encode if whole-file byte-identical WAV recovery cannot be guaranteed\n"
        << "  -fsl#             Frame size limit (512, 1024, 2048, 4096, 8192, 16384)\n"
        << "  -wm#              Wave metadata: 0=disable, 1=default (1 MiB), 46..1048576=max bytes\n"
        << "  -tt k=v           Add metadata tag item (APEv2 for .tak, native CRC-32 TagMeta for .takx)\n"
        << "  -tn#              Number of threads (0/Auto/Max = auto [default], 1..64; also parallelizes TAK-X "
           "decode)\n"
        << "  -ihs              Ignore header size (for streaming unknown lengths); also with --verify --source\n"
        << "  -v                Verify the encode: decode it and compare the PCM\n"
        << "  -fi               Show file information for a .tak/.takx (and adjacent .takc/.takxc) without decoding\n"
        << "  -version          Print the program version\n"
        << "\n"
        << "Folder Mode:\n"
        << "  " << prog_name << " -e [-x|-tak] [-p#] <in_dir> [out_dir]\n"
        << "                    Recursively encodes supported audio files via atomic temp rename and\n"
        << "                    decode-verifies each output. <out_dir>/.takc_state.tsv records what was\n"
        << "                    converted: a file is converted again when its size, modification time,\n"
        << "                    or correction file changes, or when other options are given. Both folders\n"
        << "                    may be moved. A file in <out_dir> that takc did not record is only\n"
        << "                    replaced with -overwrite. Embedded FLAC pictures over 12 MiB are not\n"
        << "                    stored; a warning names the file.\n"
        << "  " << prog_name << " -d [-f=flac|-f=wav] <in_dir> [out_dir]\n"
        << "                    The other direction: recursively converts .takx and .tak files to .wav (default)\n"
        << "                    or .flac, by the same rules. FLAC keeps tags, pictures, and cue sheets. An output\n"
        << "                    that was changed since is only replaced with -overwrite.\n"
        << "  --dry-run         With -e or -d and a folder: lists what would be converted and what would fail,\n"
        << "                    and writes nothing\n"
        << "  --copy-others     With -e or -d and a folder: copies MP3, AAC, Ogg, and Opus files, pictures, and\n"
        << "                    .cue, .log, and .m3u files unchanged into <out_dir>. Without it, lossy files are\n"
        << "                    decoded and stored lossless, and the others are left out\n"
        << "  --prune           With -e or -d and a folder: moves the outputs of moved sources and deletes the\n"
        << "                    outputs of deleted ones, if takc recorded them and they are unchanged. Not for\n"
        << "                    originals that you delete after converting them. Without --prune, takc only\n"
        << "                    names the outputs whose source is gone. --dry-run lists what would be done.\n"
        << "                    Nothing is deleted when most sources are gone, unless you use --prune=all\n"
        << "  " << prog_name << " --verify <dir>\n"
        << "                    Recursively verifies CRC-32/CRC-24 and stored MD5 for .takx/.tak files;\n"
        << "                    exits 1 when a file is damaged or the folder has none.\n"
        << "  " << prog_name << " --verify --source <music> <library>\n"
        << "                    Checks every recorded original in <music> against <library>/.takc_state.tsv\n"
        << "                    (in either direction), names changed, damaged, moved, and gone originals, and\n"
        << "                    prints how to restore damaged ones when the copy still holds the audio.\n"
        << "                    With --restore, takc puts them back itself.\n"
        << "\n"
        << "Use '-' as input or output for binary stdin/stdout piping (specify -e, -d, -t, or -fi).\n"
        << "Exit codes: 0 on success, 1 on any error or declined overwrite, 2 on partial recovery (--recover).\n\n";
}

static int run_takc_main(int argc, char **argv) {
#ifdef _WIN32
    ConsoleCpGuard const cp_guard;
    if (GetACP() != CP_UTF8) {
        (void)std::setlocale(LC_ALL, ".UTF8");
    }
#endif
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
    std::string verify_source_dir;
    bool has_verify_source = false;
    bool record_sources = false;
    bool restore_sources = false;
    bool force_encode = false;
    bool force_decode = false;
    bool explicit_decode = false;
    bool verify_flag = false;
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
    bool recover_damaged = false;
    bool dry_run = false;
    bool prune = false;
    bool prune_all = false;
    bool copy_others = false;

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "-e") {
            force_encode = true;
        } else if (arg == "-d") {
            force_decode = true;
            explicit_decode = true;
        } else if (arg == "-t") {
            test_only = true;
            force_decode = true;
        } else if (arg == "--verify") {
            verify_flag = true;
        } else if (arg == "--source") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --source requires a folder path.\n";
                return 1;
            }
            verify_source_dir = argv[++i];
            if (verify_source_dir.empty()) {
                std::cerr << "Error: --source requires a folder path.\n";
                return 1;
            }
            has_verify_source = true;
        } else if (arg == "--record") {
            record_sources = true;
        } else if (arg == "--restore") {
            restore_sources = true;
        } else if (arg.starts_with("--source=")) {
            verify_source_dir = arg.substr(9);
            if (verify_source_dir.empty()) {
                std::cerr << "Error: --source= requires a folder path.\n";
                return 1;
            }
            has_verify_source = true;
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
                std::cerr << "Error: unknown input audio format '" << val
                          << "' (run --formats to list supported formats).\n";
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
            if (bval == "auto")
                topts.backend = takio::BackendPref::Auto;
            else if (bval == "native")
                topts.backend = takio::BackendPref::Native;
            else if (bval == "ffmpeg")
                topts.backend = takio::BackendPref::FFmpeg;
            else {
                std::cerr << "Error: invalid --backend '" << arg.substr(10)
                          << "' (expected auto, native, or ffmpeg).\n";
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
        } else if (arg == "--recover") {
            recover_damaged = true;
        } else if (arg == "--dry-run") {
            dry_run = true;
        } else if (arg == "--prune" || arg == "--prune=all") {
            prune = true;
            prune_all = arg == "--prune=all";
        } else if (arg == "--copy-others") {
            copy_others = true;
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
            if (!parse_flag_int(arg.substr(18), 0, 256, taps) || (taps > 0 && taps < 4)) {
                std::cerr << "Error: invalid --max-decode-taps (0 for preset default, or 4..256).\n";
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
                if (!parse_flag_int(tval, 0, 64, threads)) {
                    std::cerr << "Error: invalid thread count '" << tval << "' (0/Auto/Max or 1 to 64).\n";
                    return 1;
                }
                cfg.threads = threads;
            }
        } else if (arg.starts_with("-fsl")) {
            int limit = 0;
            if (!parse_flag_int(arg.substr(4), 0, 16384, limit) ||
                (limit != 0 && limit != 512 && limit != 1024 && limit != 2048 && limit != 4096 && limit != 8192 &&
                 limit != 16384)) {
                std::cerr << "Error: invalid frame size limit '" << arg.substr(4)
                          << "' (512, 1024, 2048, 4096, 8192, or 16384).\n";
                return 1;
            }
            cfg.frame_size_limit = limit;
        } else if (arg.starts_with("-wm")) {
            int wm = 0;
            if (!parse_flag_int(arg.substr(3), 0, 1048576, wm) || (wm > 1 && wm < 46)) {
                std::cerr << "Error: invalid wave metadata mode '" << arg.substr(3) << "' (0, 1, or 46..1048576).\n";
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
            std::string const tkey = kv.substr(0, eq);
            std::string const tval = kv.substr(eq + 1);
            auto ieq = [](const std::string &a, const std::string &b) {
                if (a.size() != b.size()) return false;
                for (size_t idx = 0; idx < a.size(); ++idx) {
                    if (std::tolower(static_cast<unsigned char>(a[idx])) !=
                        std::tolower(static_cast<unsigned char>(b[idx]))) {
                        return false;
                    }
                }
                return true;
            };
            bool merged = false;
            for (auto &[ek, ev] : cfg.ape_tags) {
                if (ieq(ek, tkey)) {
                    constexpr size_t kMaxTagVal = 16u << 20;
                    if (ev.size() <= kMaxTagVal - 1u && tval.size() <= kMaxTagVal - ev.size() - 1u) {
                        ev.push_back('\0');
                        ev.append(tval);
                    }
                    merged = true;
                    break;
                }
            }
            if (!merged) cfg.ape_tags[tkey] = tval;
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

    if (recover_damaged && !seek_spec.empty()) {
        std::cerr << "Error: --recover cannot be combined with --seek.\n";
        return 1;
    }

    if (recover_damaged && (force_encode || want_file_info)) {
        std::cerr << "Error: --recover is only valid when decoding/testing a .takx stream.\n";
        return 1;
    }

    if (verify_flag && (force_encode || explicit_decode || want_file_info || recover_damaged)) {
        std::cerr << "Error: --verify cannot be combined with -e, -d, -fi, or --recover.\n";
        return 1;
    }

    if (verify_flag && !seek_spec.empty()) {
        std::cerr << "Error: --verify checks the whole file and cannot be combined with --seek "
                     "(use -t --seek to test a range).\n";
        return 1;
    }

    if (verify_flag && !output_file.empty()) {
        std::cerr << "Error: --verify takes a single input file or folder, not an output path.\n";
        return 1;
    }

    if ((record_sources || restore_sources) && !has_verify_source) {
        std::cerr << "Error: " << (record_sources ? "--record" : "--restore")
                  << " can only be used with --verify --source <dir> and a converted folder.\n";
        return 1;
    }
    if (has_verify_source) {
        if (!verify_flag) {
            std::cerr << "Error: --source can only be used with --verify and a folder.\n";
            return 1;
        }
        if (test_only) {
            std::cerr << "Error: --source cannot be combined with -t.\n";
            return 1;
        }
        if (require_correction || cfg.write_correction || !explicit_corr_file.empty()) {
            std::cerr << "Error: --source cannot be combined with -c.\n";
            return 1;
        }
        if (no_correction) {
            std::cerr << "Error: --source cannot be combined with -noc.\n";
            return 1;
        }
    }

    if (input_file.empty()) {
        std::cerr << "Error: No input file specified.\n";
        return 1;
    }

    bool const from_stdin = (input_file == "-");
    if (verify_flag && from_stdin) {
        test_only = true;
        force_decode = true;
        check_md5 = true;
    }
    if (from_stdin && !want_file_info && !force_encode && !force_decode) {
        std::cerr << "Error: specify -e, -d, -t, or -fi when reading from stdin ('-').\n";
        return 1;
    }

    if (!from_stdin) {
        std::error_code dir_ec;
        if (std::filesystem::is_directory(path_from_utf8(input_file), dir_ec) && !dir_ec) {
            if (!explicit_corr_file.empty()) {
                std::cerr << "Error: a correction file path (-c=<path>) cannot be given for a folder; correction "
                             "files are found beside each file.\n";
                return 1;
            }
            if (!seek_spec.empty()) {
                std::cerr << "Error: --seek cannot be used with a folder.\n";
                return 1;
            }
            if (!topts.in_format_hint.empty()) {
                std::cerr << "Error: --in-format cannot be used with a folder; the format of each file is taken from "
                             "its name.\n";
                return 1;
            }
            if (verify_flag || test_only) {
                if (want_file_info || force_encode || explicit_decode || recover_damaged ||
                    (dry_run && (!restore_sources || record_sources)) || prune || copy_others || !output_file.empty()) {
                    std::cerr << "Error: folder verify (--verify / -t) takes a single folder, no output path, no "
                                 "--prune or --copy-others, and --dry-run only with --restore.\n";
                    return 1;
                }
                FolderVerifyOptions vopts;
                vopts.input_dir = input_file;
                vopts.source_dir = verify_source_dir;
                vopts.record = record_sources;
                vopts.restore = restore_sources;
                vopts.dry_run = dry_run;
                vopts.ignore_header_size = cfg.ignore_header_size;
                vopts.threads = cfg.threads;
                vopts.no_correction = no_correction;
                vopts.require_correction = require_correction;
                vopts.quiet = quiet;
                return has_verify_source ? do_folder_verify_source(vopts) : do_folder_verify(vopts);
            }
            if (want_file_info || recover_damaged) {
                std::cerr << "Error: folder input is supported in encode (-e), decode (-d), and verify (--verify / -t) "
                             "modes only, without --recover.\n";
                return 1;
            }
            if (output_file == "-") {
                std::cerr << "Error: cannot write folder conversion output to stdout ('-').\n";
                return 1;
            }
            takio::AudioFormat decode_to = takio::AudioFormat::Unknown;
            if (force_decode) {
                if (force_tak || force_takx) {
                    std::cerr << "Error: -d converts both .tak and .takx files of a folder; -tak and -x choose what -e "
                                 "writes.\n";
                    return 1;
                }
                decode_to = topts.out_format_hint.empty() ? takio::AudioFormat::Wav
                                                          : takio::parse_format_name(topts.out_format_hint);
                if (decode_to != takio::AudioFormat::Wav && decode_to != takio::AudioFormat::Flac) {
                    std::cerr << "Error: folder conversion with -d writes .wav or .flac files only, not '"
                              << topts.out_format_hint << "'.\n";
                    return 1;
                }
                if (!topts.out_codec.empty() || topts.backend == takio::BackendPref::FFmpeg) {
                    std::cerr << "Error: --out-codec and --backend=ffmpeg cannot be used with -d and a folder.\n";
                    return 1;
                }
            } else if (!force_tak && !force_takx && !topts.out_format_hint.empty()) {
                std::cerr << "Error: folder conversion writes .tak or .takx files only, not '" << topts.out_format_hint
                          << "'; specify -tak or -x, or -d to convert back.\n";
                return 1;
            }
            if (!force_decode && cfg.write_correction && cfg.lossy_quality >= 0) {
                std::cerr << "Error: hybrid correction sidecar (-c) is not supported in folder conversion mode.\n";
                return 1;
            }
            FolderConvertOptions fopts;
            fopts.input_dir = input_file;
            fopts.output_dir = output_file;
            fopts.cfg = cfg;
            if (cfg.lossy_quality < 0) {
                fopts.cfg.write_correction = false;
                fopts.cfg.correction_file.clear();
            }
            fopts.topts = topts;
            fopts.topts.preset = cfg.preset;
            fopts.use_takx = !force_tak;
            fopts.topts.target_is_tak233 = !fopts.use_takx;
            fopts.topts.target_is_lossy_tak = (cfg.lossy_quality >= 0);
            fopts.takx_no_pitch = takx_no_pitch;
            fopts.takx_no_sparse = takx_no_sparse;
            fopts.takx_no_nlms = takx_no_nlms;
            fopts.takx_no_adaptive = takx_no_adaptive;
            fopts.no_correction = no_correction;
            fopts.require_correction = (force_decode || cfg.lossy_quality < 0) ? require_correction : false;
            fopts.quiet = quiet;
            fopts.decode_to = decode_to;
            fopts.dry_run = dry_run;
            fopts.prune = prune;
            fopts.prune_all = prune_all;
            fopts.copy_others = copy_others;
            return do_folder_convert(fopts);
        }
        if (verify_flag) {
            if (has_verify_source) {
                std::cerr << "Error: --verify --source requires a converted folder as input.\n";
                return 1;
            }
            std::error_code ex_ec;
            if (!std::filesystem::exists(path_from_utf8(input_file), ex_ec) || ex_ec) {
                std::cerr << "Error: path '" << input_file << "' does not exist.\n";
                return 1;
            }
            test_only = true;
            force_decode = true;
            check_md5 = true;
        }
    }

    if (from_stdin && has_verify_source) {
        std::cerr << "Error: --verify --source requires a converted folder, not stdin ('-').\n";
        return 1;
    }

    if (dry_run || prune || copy_others) {
        std::cerr << "Error: "
                  << (dry_run ? "--dry-run"
                      : prune ? "--prune"
                              : "--copy-others")
                  << " needs an existing folder as input.\n";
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
            stdin_magic_fmt =
                takio::detect_format_from_magic(reinterpret_cast<const uint8_t *>(peek36), static_cast<size_t>(got));
        }
        stdin_pref_buf = std::make_unique<PrefixedStreambuf>(std::cin.rdbuf(), peek36,
                                                             static_cast<size_t>(std::max<std::streamsize>(0, got)));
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
        if (!force_tak && !force_takx && !from_stdin && in_fmt != takio::AudioFormat::Unknown &&
            in_fmt != takio::AudioFormat::Tak && in_fmt != takio::AudioFormat::Takx) {
            int const ret = takio::print_foreign_file_info(input_file, in_fmt, std::cout);
            pause_if_requested(false);
            return ret;
        }
        bool const info_takx =
            !force_tak &&
            (force_takx || (from_stdin ? stdin_is_takx
                                       : (in_fmt == takio::AudioFormat::Takx || has_takx_ext(input_file) ||
                                          takx::TakxCodec::is_takx_file(input_file))));
        int const ret = info_takx ? do_takx_file_info(input_file, no_correction, explicit_corr_file)
                                  : do_file_info(input_file, no_correction, explicit_corr_file);
        pause_if_requested(false);
        return ret;
    }

    takio::AudioFormat const out_ext_fmt = takio::detect_format_from_path(output_file);
    takio::AudioFormat const out_hint_fmt =
        topts.out_format_hint.empty() ? takio::AudioFormat::Unknown : takio::parse_format_name(topts.out_format_hint);

    // Detect direct .tak <-> .takx cross-codec transcoding.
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

    bool const use_takx =
        is_cross_tak ? cross_tak_to_takx
                     : (!force_tak &&
                        (force_takx ||
                         (is_encode ? (has_takx_ext(output_file) || out_hint_fmt == takio::AudioFormat::Takx)
                                    : (from_stdin ? stdin_is_takx
                                                  : (in_fmt == takio::AudioFormat::Takx || has_takx_ext(input_file) ||
                                                     takx::TakxCodec::is_takx_file(input_file))))));

    if (recover_damaged && (is_cross_tak || is_encode)) {
        std::cerr << "Error: --recover is only valid when decoding/testing a .takx stream.\n";
        return 1;
    }

    if (is_encode && !is_cross_tak && cfg.write_correction && cfg.lossy_quality < 0) {
        std::cerr << "Error: hybrid correction (-c) requires -lossy mode.\n";
        return 1;
    }

    if (is_encode && !is_cross_tak && !force_tak && !force_takx && !output_file.empty() && output_file != "-") {
        bool const bad_ext = (out_ext_fmt != takio::AudioFormat::Unknown && out_ext_fmt != takio::AudioFormat::Tak &&
                              out_ext_fmt != takio::AudioFormat::Takx);
        bool const bad_hint = (out_hint_fmt != takio::AudioFormat::Unknown && out_hint_fmt != takio::AudioFormat::Tak &&
                               out_hint_fmt != takio::AudioFormat::Takx);
        if (bad_ext || bad_hint) {
            std::cerr << "Error: output path '" << output_file
                      << "' maps to a non-TAK format in encode mode. takc converts only to and from .tak/.takx; "
                         "specify -tak or -x explicitly to write a TAK stream there, or convert in two steps "
                         "(encode to .tak/.takx, then decode with -d).\n";
            return 1;
        }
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
        auto check_overwrite = [&](const std::string &path) -> bool {
            std::ifstream f(path);
            if (!f.good()) return true; // ok to write
            if (from_stdin) {
                std::cerr << "Error: file '" << path << "' already exists; pass -overwrite when reading from stdin.\n";
                return false;
            }
#ifdef _WIN32
            bool const interactive_stdin = (_isatty(_fileno(stdin)) != 0);
#else
            bool const interactive_stdin = (isatty(STDIN_FILENO) != 0);
#endif
            if (!interactive_stdin) {
                std::cerr << "Error: file '" << path
                          << "' already exists; pass -overwrite when stdin is non-interactive.\n";
                return false;
            }
            std::cout << "File '" << path << "' already exists. Overwrite? (y/n): ";
            std::string ans;
            if (!std::getline(std::cin, ans) || (ans != "y" && ans != "Y")) {
                std::cerr << "Aborted: destination file '" << path << "' not overwritten.\n";
                return false;
            }
            return true;
        };
        if (!check_overwrite(output_file)) return 1;
        if (enc_writes_corr) {
            std::string const cpath = cfg.correction_file.empty() ? (output_file + "c") : cfg.correction_file;
            if (!check_overwrite(cpath)) return 1;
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
            std::cout << (is_encode ? "Encoding: " : "Decoding: ") << input_file << " -> " << output_file << "\n";
        }
    }

    topts.preset = cfg.preset;
    topts.target_is_tak233 = !use_takx;
    topts.target_is_lossy_tak = (cfg.lossy_quality >= 0);

    int ret = 0;
    try {
        std::error_code ec;
        if (!test_only && !from_stdin && !to_stdout && takx::TakxCodec::is_takx_file(input_file) &&
            std::filesystem::equivalent(path_from_utf8(input_file), path_from_utf8(output_file), ec)) {
            uint64_t trailing = 0u;
            try {
                trailing = takx::TakxCodec::inspect_file(input_file).trailing_bytes;
            } catch (const std::exception &) {
                trailing = 0u; // a damaged file: the conversion below reports what is wrong with it
            }
            if (trailing > 0u) {
                throw std::runtime_error(std::to_string(trailing) + " byte(s) follow the end of the TAK-X stream in '" +
                                         input_file + "' and would be lost; choose another output file");
            }
        }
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
                        if (!seek_spec.empty()) drop_cue_sheets(eff_cfg.ape_tags);
                    }
                }
                int const drc = do_decode(input_file, mid_wav.path, false, seek_spec.empty(), true, no_correction,
                                          dec_corr_file, dec_req_corr, seek_spec, cfg.threads);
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
                ret = do_takx_encode(enc_in, output_file, eff_cfg, takx_no_pitch, takx_no_sparse, takx_no_nlms,
                                     takx_no_adaptive, quiet);
            } else {
                bool had_wave_meta = false;
                bool src_f64 = false;
                if (!from_stdin) {
                    takx::TakxStreamInfo const xinfo = takx::TakxCodec::inspect_file(input_file);
                    had_wave_meta = xinfo.exact_file_reconstructible;
                    src_f64 = (xinfo.format == takx::SampleFormat::Float64);
                    if (topts.copy_tags) {
                        merge_extracted_tags(eff_cfg.ape_tags, xinfo.tags);
                        if (!seek_spec.empty()) drop_cue_sheets(eff_cfg.ape_tags);
                    }
                    if (xinfo.channels < 1u || xinfo.channels > 6u || xinfo.sample_rate < 6000u ||
                        xinfo.sample_rate > 192000u) {
                        throw std::runtime_error("TAK 2.3.3 encoder supports 1..6 channels and 6000..192000 Hz; source "
                                                 "TAK-X stream exceeds TAK 2.3.3 encoder limits");
                    }
                    if (topts.target_pcm_bits == 0 && eff_cfg.lossy_quality < 0 &&
                        (xinfo.format == takx::SampleFormat::Int32 || xinfo.format == takx::SampleFormat::Float32 ||
                         xinfo.format == takx::SampleFormat::Float64)) {
                        throw std::runtime_error("TAK-X source uses 32/64-bit precision, while TAK 2.3.3 lossless "
                                                 "supports 8/16/24-bit integer PCM; "
                                                 "specify --pcm-bits=24 or -lossy");
                    }
                }
                int const drc = do_takx_decode(input_file, mid_wav.path, false, true, no_correction, dec_corr_file,
                                               dec_req_corr, cfg.threads, seek_spec);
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
            bool const direct_stdin_wav = from_stdin && topts.in_format_hint.empty() && !topts.raw_spec.valid &&
                                          topts.target_pcm_bits == 0 &&
                                          (in_fmt == takio::AudioFormat::Wav || in_fmt == takio::AudioFormat::Rf64 ||
                                           in_fmt == takio::AudioFormat::Unknown);
            bool const direct_file_wav = !from_stdin && topts.in_format_hint.empty() && !topts.raw_spec.valid &&
                                         topts.target_pcm_bits == 0 &&
                                         takio::is_standard_uncompressed_wav_file(input_file);

            if (direct_stdin_wav || direct_file_wav) {
                takenc::EncoderConfig eff_cfg = cfg;
                if (direct_file_wav) merge_extracted_tags(eff_cfg.ape_tags, takio::read_wav_tags(input_file, topts));
                if (use_takx) {
                    ret = do_takx_encode(input_file, output_file, eff_cfg, takx_no_pitch, takx_no_sparse, takx_no_nlms,
                                         takx_no_adaptive, quiet);
                } else {
                    ret = do_encode(input_file, output_file, eff_cfg, quiet);
                }
            } else {
                if (cfg.require_exact_file) {
                    throw std::runtime_error("--strict-archival requires an uncompressed RIFF/RF64 WAV source file");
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
                    ret = do_takx_encode(eff_in_wav, output_file, eff_cfg, takx_no_pitch, takx_no_sparse, takx_no_nlms,
                                         takx_no_adaptive, quiet);
                } else {
                    ret = do_encode(eff_in_wav, output_file, eff_cfg, quiet);
                }
            }
        } else {
            takio::AudioFormat const out_fmt =
                (out_hint_fmt != takio::AudioFormat::Unknown) ? out_hint_fmt : out_ext_fmt;
            bool const direct_wav_decode =
                test_only || ((out_fmt == takio::AudioFormat::Wav || out_fmt == takio::AudioFormat::Unknown) &&
                              topts.out_codec.empty() && topts.target_pcm_bits == 0 && !topts.raw_spec.valid);

            if (direct_wav_decode) {
                if (use_takx) {
                    ret = do_takx_decode(input_file, output_file, test_only, quiet, no_correction, explicit_corr_file,
                                         require_correction, cfg.threads, seek_spec, recover_damaged);
                } else {
                    if (recover_damaged) {
                        std::cerr << "Error: --recover is supported for TAK-X (.takx) streams only.\n";
                        return 1;
                    }
                    ret = do_decode(input_file, output_file, test_only, check_md5, quiet, no_correction,
                                    explicit_corr_file, require_correction, seek_spec, cfg.threads);
                }
            } else {
                if (!use_takx && recover_damaged) {
                    std::cerr << "Error: --recover is supported for TAK-X (.takx) streams only.\n";
                    return 1;
                }
                takio::TempWavGuard dec_wav;
                dec_wav.path = takio::make_unique_temp_path("_dec.wav");

                std::map<std::string, std::string> out_tags;
                if (topts.copy_tags && !from_stdin) {
                    if (use_takx) {
                        if (!recover_damaged) {
                            out_tags = takx::TakxCodec::inspect_file(input_file).tags;
                        }
                    } else {
                        out_tags = extract_tak_ape_tags(input_file);
                    }
                    if (!seek_spec.empty()) drop_cue_sheets(out_tags);
                }
                for (const auto &[k, v] : cfg.ape_tags) out_tags[k] = v;

                int const drc =
                    use_takx ? do_takx_decode(input_file, dec_wav.path, false, quiet, no_correction, explicit_corr_file,
                                              require_correction, cfg.threads, seek_spec, recover_damaged)
                             : do_decode(input_file, dec_wav.path, false, check_md5, quiet, no_correction,
                                         explicit_corr_file, require_correction, seek_spec, cfg.threads);
                if (drc != 0 && !(recover_damaged && drc == 2)) return drc;

                takio::encode_wav_to_foreign(dec_wav.path, output_file, out_fmt, topts, out_tags);
                ret = drc;
            }
        }
    } catch (const std::exception &e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }

    pause_if_requested(to_stdout);

    return ret;
}

#ifdef _WIN32
int main(int argc, char **argv) {
    // Convert wide Windows command-line arguments to UTF-8 across MSVC, Clang, and MinGW
    // without requiring -municode or an extra shell32 link library flag.
    using CmdLineToArgvWFn = LPWSTR *(WINAPI *)(LPCWSTR, int *);
    HMODULE const shell32 = LoadLibraryW(L"shell32.dll");
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-function-type"
#endif
    CmdLineToArgvWFn const to_argv_w =
        shell32 != nullptr ? reinterpret_cast<CmdLineToArgvWFn>(GetProcAddress(shell32, "CommandLineToArgvW"))
                           : nullptr;
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
    if (to_argv_w != nullptr) {
        int wargc = 0;
        LPWSTR *wargv = to_argv_w(GetCommandLineW(), &wargc);
        if (wargv != nullptr && wargc > 0) {
            std::vector<std::string> utf8_args;
            utf8_args.reserve(static_cast<size_t>(wargc));
            for (int i = 0; i < wargc; ++i) {
                const wchar_t *ws = wargv[i];
                if (ws == nullptr || ws[0] == L'\0') {
                    utf8_args.emplace_back();
                    continue;
                }
                int const needed = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
                if (needed <= 1) {
                    utf8_args.emplace_back();
                    continue;
                }
                std::string s(static_cast<size_t>(needed - 1), '\0');
                WideCharToMultiByte(CP_UTF8, 0, ws, -1, s.data(), needed, nullptr, nullptr);
                utf8_args.push_back(std::move(s));
            }
            LocalFree(static_cast<HLOCAL>(wargv));
            if (shell32 != nullptr) FreeLibrary(shell32);
            std::vector<char *> c_argv;
            c_argv.reserve(utf8_args.size() + 1u);
            for (auto &s : utf8_args) c_argv.push_back(s.data());
            c_argv.push_back(nullptr);
            return run_takc_main(wargc, c_argv.data());
        }
        if (wargv != nullptr) LocalFree(static_cast<HLOCAL>(wargv));
    }
    if (shell32 != nullptr) FreeLibrary(shell32);
    return run_takc_main(argc, argv);
}
#else
int main(int argc, char **argv) {
    return run_takc_main(argc, argv);
}
#endif
