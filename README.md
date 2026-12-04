# TAKX Audio Codec

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![C++20](https://img.shields.io/badge/C%2B%2B-20%20%2F%2023-00599C.svg)](CMakeLists.txt)
[![CMake](https://img.shields.io/badge/Build-CMake%20%7C%20Single--Command-brightgreen.svg)](CMakeLists.txt)

**TAKX Audio Codec** is a high-compression, high-speed open-source C++20 audio codec suite combining:

1. **TAK-X v2.1 (`.takx` / `.takxc`)** — an unconstrained next-generation lossless and psychoacoustic hybrid audio codec (`TKX2`, 100% backwards-compatible with v2 streams) supporting bit-exact `8`/`16`/`24`/`32`-bit integer PCM and bit-exact `32`/`64`-bit IEEE-754 floating-point audio (`1..32` channels, `1..768` kHz). Achieves **`59.42%`** (`-1.14 pp` below Reference TAK 2.3.3 `-p4m`, `-1.96 pp` below WavPack `-hh`, and **`-3.15 pp` below FLAC `-8`**) on studio music while decoding up to **`1,245x` real-time** (`-p0`, on par with FLAC `-8`), **`698x` real-time** (`-p1`), and **`535x` real-time** (`-p2`) via bit-exact AVX2/NEON SIMD and parallel frame decoding.
2. **Enhanced TAK 2.3.3 Compatibility (`.tak` / `.takc`)** — a 100% bitstream-interoperable open-source TAK 2.3.3 encoder and decoder verified against official `Takc.exe` and `FFmpeg`. Features Block-8 Triangular Lookahead AVX2 LPC, SIMD decorrelation & PCM packing, persistent-pool multi-threaded frame decoding (**`1,313x` RT** at `-p2` and **`1,199x` RT** at `-p4m` — **on par with FLAC `-8` and `3.5x–3.9x` faster than Reference `Takc.exe`**), plus LPC-prewhitened cross-channel FIR and exact causal Covariance Cholesky IRLS-L1 encoding (**`59.96%`** at `-p4m`, `-0.60 pp` below Reference `Takc.exe -p4m`).
3. **Multi-Format Lossless & Lossy CLI Transcoder (`takc`)** — zero-compile-dependency built-in C++20 codecs (**RFC 9639 FLAC**, **QOA**, **G.711**, **IMA/MS-ADPCM**, **WAV/RF64/Wave64/AIFF/AIFC/CAF/AU/Raw**), direct **`.tak` <-> `.takx`** cross-transcoding with tag preservation, and a safe subprocess FFmpeg bridge for **WavPack**, **ALAC**, **TTA**, **APE**, **MP3**, **Opus**, **Ogg Vorbis**, **AAC**, **AC-3**, **E-AC-3**, **MP2**, and **WMA**.

---

## Key Features

- **TAK-X v2.1 Next-Generation Compression (`TKX2`)**
  - Bit-exact `Int8`, `Int16`, `Int24`, `Int32`, `Float32`, and `Float64` PCM (preserving `-0.0`, subnormals, `±Inf`, arbitrary NaN payloads, and `>0 dBFS` DAW peaks).
  - Up to `32` channels and `768 kHz` sample rates, RIFF WAV & EBU RF64 (`>4 GiB`) whole-file archival, CRC-32 per chunk, canonical PCM MD5, native UTF-8 `TagMeta`, and delta-packed 6-byte O(1) 64-bit `SeekTable`.
  - **Extended v2.1 Predictor Stack**: Q12/Q15 companded PARCOR & Direct Q15 dense LPC (`<= 252` taps) fitted via Levinson, Closed-Loop Quantized Burg, and exact causal Covariance Cholesky IRLS-L1; hard-clipping `RangeClamp`; up to 16 DP variable-boundary subframes; fractional-delay LTP & greedy OMP Sparse LPC; **Cascaded Block-Tiled Division-Free Q15 Huber-NLMS** (`0..4` stages, `16..512` temporal + `32/64` non-causal cross-channel taps, `B in {1, 4, 8}`, in-place AVX2 == scalar bit-exact); pre-whitened IRLS-L1 stereo FIR up to **31 taps** (AVX2 `i16`/`i32`) + multichannel spanning forest.
  - **Mode 5 `FastRans16` Entropy Coding**: 4-way interleaved 32-bit rANS with single-instruction 16-bit renormalization, branchless Mag+Sign decoding, 8 KiB L1-resident lookup tables (`8` GGD shapes $\beta \in [0.65, 2.35]$ $\times$ `24` 1/8-octave scales, `M = 2048`), Viterbi-DP partition lengths `{16, 32, 64, 128}`, and segment-hoisted causal/cross-channel volatility modulation.
  - Optional psychoacoustic lossy (`-lossy0..5`) and hybrid lossless restoration sidecar (`.takxc` / `"TKXC"`) with synchronized O(1) `--seek`.
- **Full TAK 2.3.3 Compatibility (`tBaK`)**
  - Selectable via `.tak` extension or `-tak` / `--compat` / `--format=tak`; auto-detected on files and binary `stdin` (`-`) pipes by stream magic.
  - **FLAC-class decoding speed**: Block-8 Triangular Lookahead AVX2 LPC, 4-sample AVX2 decorrelation FIR, vectorized PCM packing, 512 KiB buffered I/O, and persistent-pool multi-threaded parallel frame decoding.
  - **Superior compression**: LPC-prewhitened cross-channel FIR/factor decorrelation, exact causal Covariance Cholesky IRLS-L1 -> PARCOR, closed-loop quantized Burg, and DP entropy partitioning — outperforming Reference `Takc.exe` while remaining 100% decodable by `Takc.exe` and `FFmpeg`.
- **Zero-Dependency Native + FFmpeg Multi-Format CLI**
  - Direct encoding from and decoding to 20+ lossless and lossy audio formats, with automatic `APEv2` <-> `TagMeta` <-> `VORBIS_COMMENT` / `ID3` tag propagation and sample-accurate `--seek=S[:E]` slicing directly into foreign formats.
- **Zero External Compile-Time Dependencies**
  - Builds cleanly with CMake or a single `clang++` / `g++ -std=c++20` command across Windows, Linux, and macOS (x86-64, x86, and ARM64), compiling with `-Wall -Wextra -Wpedantic` and zero warnings.

---

## Benchmarks

### Studio Music Corpus (8 Tracks, 16-bit/44.1 kHz & 24-bit/48 kHz, `22.84 MB` PCM) & 180s WAV Decode

All lossless outputs verified 100% bit-exact (MD5 / SHA-256; all `.tak` streams additionally verified by official `Takc.exe -t` and `FFmpeg`). Decode throughput measured head-to-head in the same session on a 180.0-second 16-bit/44.1 kHz stereo file-to-WAV decode (`31.75 MB` PCM, median of 3 runs after warmup, 8-thread AVX2 host):

| Codec | Corpus Size (Bytes) | Ratio (% PCM) | vs Ref TAK `-p4m` | vs FLAC `-8` | 180s WAV Decode (1-thr) | 180s WAV Decode (auto) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| **TAK-X v2.1 `-p4m`** | **`13,571,690`** | **`59.42%`** | **`-1.14 pp`** | **`-3.15 pp`** | — | — |
| **TAK-X v2.1 `-p3`** | `13,612,622` | `59.60%` | `-0.96 pp` | `-2.97 pp` | — | — |
| **TAK-X v2.1 `-p2`** | `13,659,889` | `59.80%` | `-0.75 pp` | `-2.77 pp` | `122.3x` RT (`1,472 ms`) | **`535.3x` RT** (`336 ms`) |
| **TAKX (TAK 2.3.3 mode) `-p4m`** | `13,695,803` | `59.96%` | `-0.60 pp` | `-2.61 pp` | **`462.0x` RT** (`390 ms`) | **`1,198.9x` RT** (`150 ms`) |
| **TAKX (TAK 2.3.3 mode) `-p2`** | `13,783,297` | `60.34%` | `-0.21 pp` | `-2.23 pp` | **`470.2x` RT** (`383 ms`) | **`1,313.1x` RT** (`137 ms`) |
| **TAK-X v2.1 `-p1`** | `13,794,896` | `60.39%` | `-0.16 pp` | `-2.17 pp` | `187.6x` RT (`960 ms`) | **`698.2x` RT** (`258 ms`) |
| Reference TAK 2.3.3 `-p4m` | `13,831,908` | `60.56%` | `0.00 pp` | `-2.01 pp` | `347.5x` RT (`518 ms`) | N/A (1-thr) |
| Reference TAK 2.3.3 `-p2` | `13,976,432` | `61.19%` | `+0.63 pp` | `-1.38 pp` | `338.4x` RT (`532 ms`) | N/A (1-thr) |
| WavPack `-hh` (FFmpeg) | `14,019,608` | `61.38%` | `+0.82 pp` | `-1.19 pp` | `107.9x` RT (`1,669 ms`) | `259.5x` RT (`694 ms`) |
| FLAC `-8` (FFmpeg) | `14,291,607` | `62.57%` | `+2.01 pp` | `0.00 pp` | `590.2x` RT (`305 ms`) | `1,431.6x` RT (`126 ms`) |
| **TAK-X v2.1 `-p0`** (`165x` RT enc) | `14,389,572` | `63.00%` | `+2.44 pp` | `+0.43 pp` | `379.8x` RT (`474 ms`) | **`1,244.5x` RT** (`145 ms`) |

### Extended Mastering & High-Resolution Formats (100% Bit-Exact Lossless)

| Format | TAK-X v2 `-p2` | TAK-X v2 `-p4` | WavPack `-hh` | FLAC `-8` | TAK 2.3.3 |
| :--- | ---: | ---: | ---: | ---: | :---: |
| 32-bit Integer PCM (24->32 DAW) | `47.21%` | **`47.18%`** | `47.46%` | `48.15%` | Unsupported |
| 32-bit IEEE Float (DAW stem) | `47.21%` | **`47.19%`** | `47.46%` | Unsupported | Unsupported |
| 32-bit IEEE Float (`+3 dB` >0 dBFS) | `68.09%` | **`68.05%`** | `68.64%` | Unsupported | Unsupported |
| 64-bit IEEE Double (DAW stem) | `13.01%` | **`12.99%`** | Unsupported | Unsupported | Unsupported |
| 64-bit IEEE Double (`+3 dB` 53-bit) | `79.35%` | **`79.33%`** | Unsupported | Unsupported | Unsupported |
| 16-Channel 48 kHz Multitrack | `70.10%` | **`69.77%`** | `72.20%` | Unsupported (`>8 ch`) | Unsupported |
| 384 kHz 24-bit Stereo | `37.45%` | **`37.30%`** | `65.43%` | `67.48%` | Unsupported |

---

## Supported Multi-Format CLI Matrix

Run `takc --formats` at any time to display the built-in format table.

| Category | Formats / Extensions | Backend | `.tak` (TAK 2.3.3) | `.takx` (TAK-X v2) |
| :--- | :--- | :--- | :---: | :---: |
| **Native TAK Family** | `.tak` (`+ .takc`), `.takx` (`+ .takxc`) | Built-in C++20 | R / W / Cross | R / W / Cross |
| **Uncompressed / Broadcast** | `.wav`, `.rf64`, `.w64`, `.aiff`, `.aifc`, `.caf`, `.au`, `.raw` | Built-in C++20 | `8/16/24`-bit (`--pcm-bits` for `32/f32/f64`) | Exact `Int8..32`, `Float32`, `Float64` |
| **Lossless Codecs** | `.flac` (RFC 9639, `8/16/24/32`-bit) | Built-in C++20 + FFmpeg | Bidirectional R / W | Bidirectional R / W |
| **Lossless Codecs** | `.wv` (WavPack incl. `Float32`), `.m4a`/`.alac` (ALAC), `.tta` | FFmpeg bridge | Bidirectional R / W | Bidirectional R / W |
| **Lossless Inputs** | `.ape` (Monkey's Audio), `.shn`, `.mlp`, `.thd` | FFmpeg bridge | Encode -> `.tak` | Encode -> `.takx` |
| **Native Lossy Codecs** | `.qoa` (Quite OK Audio), `.ulaw`, `.alaw`, WAV/AIFC/AU `G.711` & `IMA`/`MS-ADPCM` | Built-in C++20 | Bidirectional R / W | Bidirectional R / W |
| **Perceptual Lossy Codecs** | `.mp3`, `.opus`, `.ogg`, `.aac`, `.m4a -oc=aac`, `.ac3`, `.eac3`, `.mp2`, `.wma` | FFmpeg bridge | Bidirectional R / W | Bidirectional R / W |

> **Note:** Built-in Tier-1 codecs (`WAV`, `RF64`, `Wave64`, `AIFF`/`AIFC`, `CAF`, `AU`, `Raw`, `FLAC`, `QOA`, `G.711`, `ADPCM`, `TAK`, `TAK-X`) work with **zero external dependencies** (`--backend=native`). Tier-2 codecs invoke `ffmpeg`/`ffprobe` directly via safe OS process APIs (`CreateProcessW` / `execvp`, never a shell) when `ffmpeg` is present on `PATH`.

---

## Building

Requires CMake `>= 3.16` and a C++20 compiler (`clang++`, `g++`, or MSVC).

### CMake (Recommended)

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
```

The CLI binary is produced at `build/bin/takc` (or `build/bin/Release/takc.exe` on multi-config Visual Studio generators).

### Single-Command Compile (No CMake Required)

```sh
clang++ -std=c++23 -O2 -pthread -Iinclude \
    src/takx/*.cpp src/io/*.cpp src/tak_compat/*.cpp src/cli/takc.cpp \
    -o takc
```

### Sanitizer Build (ASan + UBSan)

```sh
cmake -B build_san -DCMAKE_BUILD_TYPE=Debug -DENABLE_SANITIZERS=ON
cmake --build build_san --parallel
```

---

## Quick-Start Usage

```sh
# Encode next-generation TAK-X v2 (inferred from .takx extension or -x)
takc -p4m input.wav output.takx

# Encode TAK 2.3.3 compatible stream (inferred from .tak or --compat)
takc -p2 -md5 input.wav output.tak

# Encode directly from FLAC, WavPack, ALAC, MP3, Opus, AIFF, Wave64, CAF, QOA, etc.
takc -p2 track.flac track.takx
takc -p2 track.wv track.tak

# Decode .tak or .takx directly to WAV, FLAC, Opus, MP3, M4A, QOA, etc.
takc -d output.takx restored.wav
takc -d output.takx restored.flac
takc -d -b=160k output.takx portable.opus
takc -d -V=2 output.tak portable.mp3

# Direct .tak <-> .takx cross-codec transcoding (preserves tags & WAV archival metadata)
takc -p4m legacy.tak upgraded.takx
takc -p2 upgraded.takx compat.tak

# Psychoacoustic hybrid mode: playable lossy core + bit-exact lossless restoration sidecar
takc -x -p2 -lossy3 -c input.wav hybrid.takx      # writes hybrid.takx + hybrid.takxc
takc -d -noc hybrid.takx lossy_only.wav           # standalone lossy decode
takc -d hybrid.takx lossless_exact.wav            # auto-restores 100% bit-exact WAV

# Sample-accurate O(1) seek slicing directly into FLAC or WAV
takc -d --seek=1.5s:5.0s output.takx clip.flac

# Inspect metadata, seek tables, checksums, and tags (supports .tak, .takx, .flac, .wav, etc.)
takc -fi output.takx

# Binary stdin/stdout piping with automatic magic-byte format detection
cat track.flac | takc -e -x -p2 - - | takc -d -f=flac - - > roundtrip.flac
```

### CLI Options Reference

| Flag | Description |
| :--- | :--- |
| `-e` / `-d` / `-t` | Force encode, decode, or integrity test (CRC + MD5 verification, no audio output) |
| `-x`, `--takx`, `--format=takx` | Use **TAK-X v2** format (`.takx` / `.takxc`) |
| `-tak`, `--compat`, `--format=tak` | Force **TAK 2.3.3** compatible format (`.tak` / `.takc`) |
| `--formats` | List all supported lossless and lossy audio formats and backends |
| `-f=<FMT>`, `--out-format=<FMT>` | Explicit output format (also auto-sets extension when output filename is omitted) |
| `--in-format=<FMT>` | Explicit input format hint (for `stdin` `-` or extensionless inputs) |
| `-oc=<CODEC>`, `--out-codec=<C>` | Explicit output sub-codec (e.g. `alac`/`aac` for `.m4a`; `pcm`/`ulaw`/`alaw`/`adpcm` for `.wav`) |
| `-b=<RATE>`, `--bitrate=<RATE>` | Target bitrate for lossy formats (e.g. `128k`, `192k`, `256k`, `320k`) |
| `-V=<Q>`, `--vbr=<Q>` | Target VBR quality (`0..9` for MP3 LAME, `0..10` for Ogg Vorbis) |
| `--raw=<SR>:<CH>:<FMT>` | Headerless raw audio spec (e.g. `44100:2:s16le`, `48000:2:f32be`, `8000:1:ulaw`) |
| `--pcm-bits=<8\|16\|24\|32>` | Convert integer PCM bit depth during encode, decode, or `.takx` -> `.tak` transcoding |
| `--backend=<auto\|native\|ffmpeg>` | Select transcoding backend (`auto` prefers built-in C++20 codecs first) |
| `-p0`..`-p4` (`e`/`m`), `-pMax`, `-p5` | Compression preset (`-p0` fastest, `-p2` default, `-p4m`/`-pMax` maximum compression) |
| `-lossy[#]` | Optional psychoacoustic lossy mode (`0` Compact .. `5` Audiophile, default `3`; off = lossless) |
| `-c[=path]` / `-noc` | Hybrid correction sidecar (`.takc` / `.takxc`) emit/require, or ignore for standalone lossy |
| `-st[=N]` / `--seek=S[:E]` | Write TAK `SeekTable` (TAK-X always embeds a 64-bit SeekTable) / sample-accurate range decode |
| `-dcl=W`, `--max-decode-taps=N` | Explicit decoder-complexity RD constraint (`J = B + W * C_d`) / hard tap cap |
| `--strict-archival` | Require guaranteed whole-file byte-identical WAV/RF64 recovery |
| `-tt k=v` / `--no-tags` | Add UTF-8 metadata tag / suppress automatic cross-format tag propagation |
| `-tn#` | Thread count (`0`/`Auto`/`Max` = automatic, `1..256`; parallelizes encode & both TAK 2.3.3 and TAK-X decode) |
| `-md5`, `-v`, `-fi`, `-wm#`, `-fsl#`, `-ihs`, `-overwrite`, `-q` | Checksum, post-encode verify, file info, wave metadata limit, frame limit, streaming length, overwrite, quiet |

---

## Using as a C++20 Library

Add the repository via `add_subdirectory` or `FetchContent` and link only the targets you need:

```cmake
add_subdirectory(TAKX-Audio-Codec)
target_link_libraries(your_app PRIVATE takx_core tak_io)
# Optional TAK 2.3.3 compatibility targets (LGPL-2.1-or-later):
# target_link_libraries(your_app PRIVATE takdec_core takenc_core)
```

```cpp
#include "takx/takx_codec.hpp"

takx::TakxConfig cfg;
cfg.preset = 2;
auto enc = takx::TakxCodec::encode_file("input.wav", "output.takx", cfg);

takx::TakxDecodeOptions dec_opts;
dec_opts.verify_md5 = true;
auto dec = takx::TakxCodec::decode_file("output.takx", "restored.wav", dec_opts);
```

---

## Repository Structure

```text
.
├── CMakeLists.txt              # Modular C++20 CMake build, CTest, and install targets
├── LICENSE                     # MIT License (TAKX Audio Codec project license)
├── LICENSE-LGPL-2.1            # GNU LGPL v2.1 (vendored TAK 2.3.3 compatibility core)
├── NOTICE                      # Per-component license & third-party attribution summary
├── .github/workflows/          # Cross-platform CI, ASan+UBSan fuzzing, & TAK 2.3.3 matrix
├── docs/
│   ├── TAKX_FORMAT.md          # TAK-X v2 (TKX2 / TKXC) specification
│   ├── TAK_FORMAT.md           # TAK 2.3.3 format specification
│   └── EXPERIMENTS.md          # Codec compression & performance experiment log
├── include/
│   ├── takx/                   # TAK-X v2 public headers (MIT)
│   ├── tak_io/                 # Multi-format transcoder public header (MIT)
│   ├── tak_encoder/            # TAK 2.3.3 encoder & psychoacoustic headers
│   └── tak_decoder/            # TAK 2.3.3 decoder, SIMD & seek headers
├── src/
│   ├── takx/                   # TAK-X v2 predictor, NLMS, LTP, OMP, rANS codec (MIT)
│   ├── io/                     # Native FLAC/QOA/G.711/ADPCM/containers + FFmpeg bridge (MIT)
│   ├── tak_compat/             # TAK 2.3.3 encoder & decoder compatibility core (LGPL-2.1+)
│   └── cli/                    # Unified `takc` CLI front-end
├── tests/
│   ├── test_takx.py            # 67-check TAK-X v2/v2.1 format, seek, hybrid, pipe, & corruption suite
│   ├── test_multiformat.py     # Multi-format native & FFmpeg lossless/lossy CLI test suite
│   ├── test_sanitizers.py      # 26-check ASan + UBSan edge-case & 189-stream hostile fuzzing suite
│   ├── test_roundtrip.py       # TAK 2.3.3 multi-rate/channel/preset roundtrip matrix
│   ├── test_loud_stereo.py     # High-amplitude stereo decorrelation regression suite
│   ├── test_decorrelation_fixtures.py
│   ├── test_decoder_matrix.py  # Reference TAK 2.3.3 decoder cross-check (optional TAKC_EXE)
│   ├── test_encoder_matrix.py  # Reference TAK 2.3.3 encoder cross-check (optional TAKC_EXE)
│   ├── fixtures/               # Compact WAV & reference TAK test fixtures
│   └── run_all.sh              # Single-command full verification runner
└── tools/
    └── trace_bits.py           # TAK bitstream bit-budget analyzer
```

---

## Verification

Run the built-in CTest suite after building:

```sh
ctest --test-dir build -C Release --output-on-failure
```

Or run every verification suite in one shot:

```sh
sh tests/run_all.sh
```

Run the ASan + UBSan fuzzing suite on a sanitizer build:

```sh
python3 tests/test_sanitizers.py build_san/bin/takc
```

---

## License & Acknowledgments

- **Original TAK-X Audio Codec code** (`include/takx/`, `src/takx/`, `include/tak_io/`, `src/io/`, `tests/test_takx.py`, `tests/test_multiformat.py`, `tests/test_sanitizers.py`, documentation, CMake, and CI) is licensed under the **[MIT License](LICENSE)** (Copyright (c) 2026 mkduncan).
- **TAK 2.3.3 compatibility components** (`src/tak_compat/`, `include/tak_decoder/`, `include/tak_encoder/`, `src/cli/takc.cpp`) build on **[Snesnopic/takdecomp](https://github.com/Snesnopic/takdecomp)** (Copyright (c) 2026 Snesnopic) and FFmpeg's TAK decoder (`libavcodec/tak*`, Copyright (c) 2012, 2015 Paul B Mahol), and remain licensed under the **[GNU LGPL v2.1 or later](LICENSE-LGPL-2.1)**. See [NOTICE](NOTICE) for full details.
- TAK (Tom's lossless Audio Kompressor) and the proprietary `Takc.exe` binary are by Thomas Becker. This project is an independent open-source project, is not affiliated with Thomas Becker, and includes none of his proprietary software.
