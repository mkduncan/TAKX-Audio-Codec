# TAKX Audio Codec

[![Build & Test](https://github.com/mkduncan/TAKX-Audio-Codec/actions/workflows/ci.yml/badge.svg)](https://github.com/mkduncan/TAKX-Audio-Codec/actions/workflows/ci.yml)
[![TAK 2.3.3 Reference Compatibility](https://github.com/mkduncan/TAKX-Audio-Codec/actions/workflows/matrix_compat.yml/badge.svg)](https://github.com/mkduncan/TAKX-Audio-Codec/actions/workflows/matrix_compat.yml)
[![Version: 2.1.0](https://img.shields.io/badge/Version-2.1.0-informational.svg)](include/takx/version.hpp)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C.svg)](CMakeLists.txt)
[![License: MIT / LGPL-2.1-or-later](https://img.shields.io/badge/License-MIT%20%2F%20LGPL--2.1--or--later-blue.svg)](NOTICE)

**TAKX Audio Codec** is a zero-dependency C++20 lossless and hybrid audio codec suite built around one CLI (`takc`) and four static libraries (`takx::takx_core`, `takx::tak_io`, `takx::takdec_core`, and `takx::takenc_core`). Its original format, **TAK-X** (`.takx` / `.takxc`, specified in [docs/TAKX_FORMAT.md](docs/TAKX_FORMAT.md)), pairs stacked linear prediction and cascaded integer Huber-NLMS adaptive filtering with interleaved rANS entropy coding. The suite also includes an open-source TAK 2.3.3-compatible encoder and decoder extending `Snesnopic/takdecomp` and FFmpeg's TAK decoder (`LGPL-2.1-or-later`), plus built-in multi-format transcoding (with `ffmpeg` supported as an optional runtime helper).

- **Compression:** On the 8-track studio corpus below (`22,842,000` B PCM), TAK-X v2.1 `-p4m` compresses to 59.42% of PCM (-1.14 pp vs Reference TAK 2.3.3 `-p4m`, -3.15 pp vs `FLAC -8 (FFmpeg)`), and TAK 2.3.3 compatibility mode reaches 59.96% at `-p4m`.
- **Decode speed:** On a 180 s stereo track (`i5-1135G7`, AVX2, Clang 23), parallel decoding reaches 1,352x real-time for TAK 2.3.3 `-p2` (alongside `FLAC -8 (FFmpeg)` at 1,398x), 1,025x for TAK-X `-p0`, and 505x for TAK-X `-p2`.
- **Verification:** CI builds and tests 7 OS/architecture/compiler targets, runs C++20 unit tests and ASan+UBSan fuzzing (189 mutated/truncated streams), checks normative TAK-X conformance vectors, and cross-checks TAK 2.3.3 bitstreams against Reference `Takc.exe` 2.3.3 under Wine (810 encoder, 270 decoder, 48 loud-stereo, and 65 matrix checks).

---

## Key Features

- **TAK-X v2.1 Compression (`TKX2`)**
  - Bit-exact `Int8`, `Int16`, `Int24`, `Int32`, `Float32`, and `Float64` PCM (preserving `-0.0`, subnormals, `±Inf`, arbitrary NaN payloads, and `>0 dBFS` peaks).
  - `1..32` channels, `1..768 kHz` sample rates, RIFF WAV & EBU RF64 (`>4 GiB`) whole-file archival, IEEE CRC-32 per chunk, canonical PCM MD5, native UTF-8 `TagMeta`, and delta-packed 6-byte O(1) 64-bit `SeekTable`.
  - **Predictor stack**: Q13/Q15 companded PARCOR & Direct Q15 dense LPC (`<= 252` taps) fitted via Levinson, Closed-Loop Quantized Burg, and causal Covariance Cholesky IRLS-L1; hard-clipping `RangeClamp`; up to 16 DP variable-boundary subframes; fractional-delay LTP & greedy OMP Sparse LPC; **Cascaded Block-Tiled Division-Free Q15 Huber-NLMS** (`0..4` stages, `16..512` temporal + `32/64` non-causal cross-channel taps, `B in {1, 4, 8}`, AVX2 bit-identical to scalar); pre-whitened IRLS-L1 stereo FIR up to **31 taps** + multichannel spanning forest.
  - **Mode 5 `FastRans16` entropy coding**: 4-way interleaved 32-bit rANS with 16-bit renormalization, branchless Mag+Sign decoding, 8 KiB L1-resident LUTs (`8` GGD shapes $\beta \in [0.65, 2.35]$ $\times$ `24` 1/8-octave scales, `M = 2048`), Viterbi-DP partition lengths `{16, 32, 64, 128}`, and causal/cross-channel volatility modulation.
  - Optional psychoacoustic lossy (`-lossy0..5`) and hybrid lossless restoration sidecar (`.takxc` / `"TKXC"`) with synchronized O(1) `--seek`.
- **TAK 2.3.3 Compatibility (`tBaK`)**
  - Selectable via `.tak` extension or `-tak` / `--compat` / `--format=tak`; auto-detected on files and binary `stdin` (`-`) pipes by magic bytes.
  - Cross-checked in CI against Thomas Becker's reference `Takc.exe` binary across 8/16/24-bit, 1/2/6-channel, 44.1–192 kHz matrices.
- **SIMD & Threading Coverage**
  - **x86-64 & x86 32-bit**: runtime CPUID-dispatched AVX2 (and FMA where supported) plus SSE2 (with portable scalar fallback on pre-SSE2 32-bit x86) across LPC reconstruction, decorrelation FIR, Huber-NLMS, residual calculation, autocorrelation/Burg, and PCM packing.
  - **ARM64 (NEON)**: NEON currently accelerates **4 kernels** in [simd_dot.hpp](include/tak_decoder/simd_dot.hpp) (`dot_i16_neon`, `autocorr_range_d_neon`, `burg_dot_d_neon`, and `burg_update_d_neon`), used by TAK 2.3.3 dot products and TAK 2.3.3 / TAK-X encoder autocorrelation and Burg estimation. The TAK-X DSP modules under [src/takx/](src/takx/) have no dedicated NEON kernels; ARM64 LPC reconstruction, decorrelation FIR, Huber-NLMS, and PCM packing run portable scalar C++20.
  - **Multi-threading**: persistent bounded-queue worker pool (`-tn#`) parallelizes encoding and decoding in both TAK 2.3.3 and TAK-X modes with deterministic byte-identical output across thread counts.
- **Zero Compile-Time Third-Party Dependencies**
  - Links only the C++20 standard library and OS threads (`Threads::Threads`). Builds with zero compiler warnings across all CI-verified platforms and compilers listed under [Building](#building).

---

## Benchmarks

Every table below is generated by [tools/benchmark.py](tools/benchmark.py), which verifies bit-exact PCM identity on every lossless output and reports host hardware and tool versions.

**Measured environment (all three tables):**
- **Host**: `11th Gen Intel(R) Core(TM) i5-1135G7 @ 2.40GHz` (4 cores / 8 logical CPUs, AVX2/FMA, Windows AMD64)
- **Tools**: `takc` `2.1.0` (Clang 23 Release, C++20), Reference `Takc.exe` `2.3.3` (32-bit), `FFmpeg 9.0.2` (`gyan.dev`), Python `3.12.10`
- **Timing method**: Encode speed is aggregate corpus duration / total wall-clock encode time; decode timings are median of 3 runs after 1 warmup pass.

### 1. Studio Music Corpus (8 Tracks, `22,842,000` B PCM) & 180 s WAV Decode (`31,752,000` B PCM)

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/benchmark_chart_dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="docs/assets/benchmark_chart_light.svg">
    <img alt="Studio Music Corpus Compression (% of Raw PCM — lower is better)" src="docs/assets/benchmark_chart_light.svg" width="860">
  </picture>
</p>

```sh
python tools/benchmark.py --dir <studio_wav_dir> --glob "0*.wav" --long <long_180s.wav> --presets full --runs 3
```

| Codec | Corpus Size (Bytes) | Ratio (% PCM) | vs Ref TAK `-p4m` | vs FLAC `-8` (FFmpeg) | Encode Speed | 180s WAV Decode (1-thr) | 180s WAV Decode (auto) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **TAK-X v2.1 `-p4m`** | **`13,571,690`** | **`59.42%`** | **`-1.14 pp`** | **`-3.15 pp`** | `0.2x` RT | — | — |
| **TAK-X v2.1 `-p3`** | `13,612,622` | `59.59%` | `-0.96 pp` | `-2.97 pp` | `0.8x` RT | — | — |
| **TAK-X v2.1 `-p2`** | `13,659,889` | `59.80%` | `-0.75 pp` | `-2.77 pp` | `1.9x` RT | `104.8x` RT (`1,718 ms`) | `505.1x` RT (`356 ms`) |
| **TAKX (TAK 2.3.3 mode) `-p4m`** | `13,695,803` | `59.96%` | `-0.60 pp` | `-2.61 pp` | `0.5x` RT | `338.1x` RT (`532 ms`) | `987.5x` RT (`182 ms`) |
| **TAKX (TAK 2.3.3 mode) `-p2`** | `13,783,297` | `60.34%` | `-0.21 pp` | `-2.23 pp` | `1.1x` RT | `511.6x` RT (`352 ms`) | **`1,352.1x` RT** (`133 ms`) |
| **TAK-X v2.1 `-p1`** | `13,794,896` | `60.39%` | `-0.16 pp` | `-2.17 pp` | `9.5x` RT | `175.1x` RT (`1,028 ms`) | `768.3x` RT (`234 ms`) |
| Reference TAK 2.3.3 `-p4m` | `13,831,908` | `60.55%` | `0.00 pp` | `-2.01 pp` | `60.9x` RT | `360.6x` RT (`499 ms`) | N/A (1-thr) |
| Reference TAK 2.3.3 `-p2` | `13,976,432` | `61.19%` | `+0.63 pp` | `-1.38 pp` | `216.6x` RT | `353.0x` RT (`510 ms`) | N/A (1-thr) |
| WavPack `-hh` (FFmpeg) | `14,019,608` | `61.38%` | `+0.82 pp` | `-1.19 pp` | `1.4x` RT | `88.5x` RT (`2,033 ms`) | `368.1x` RT (`489 ms`) |
| FLAC `-8` (FFmpeg) | `14,291,607` | `62.57%` | `+2.01 pp` | `0.00 pp` | `72.2x` RT | `482.7x` RT (`373 ms`) | `1,398.2x` RT (`129 ms`) |
| **TAK-X v2.1 `-p0`** | `14,389,572` | `63.00%` | `+2.44 pp` | `+0.43 pp` | `115.9x` RT | `270.3x` RT (`666 ms`) | `1,025.0x` RT (`176 ms`) |

> **Note on labels & redistribution:** `FLAC -8 (FFmpeg)` (`-c:a flac -compression_level 8`) and `WavPack -hh (FFmpeg)` (`-c:a wavpack -compression_level 6`) use FFmpeg's built-in encoders rather than standalone reference `flac`/`wavpack` CLIs. The studio corpus consists of copyrighted commercial recordings and **cannot be redistributed** in this repository; run `python tools/benchmark.py --dir <your_wavs>` on any local WAV directory, or reproduce Tables 2 and 3 below from scratch.

<details>
<summary><strong>Studio Corpus Manifest (8 × 15.00 s excerpts = 120.00 s, 22,842,000 B PCM; plus 180.00 s decode track)</strong></summary>

| Track | Excerpt Window | Duration | Format | PCM Bytes | Redistributable |
| :--- | :---: | ---: | :--- | ---: | :---: |
| Steely Dan — *Aja* | `01:00–01:15` | `15.00 s` | Int16, 2 ch, 44.1 kHz | `2,646,000` | No (commercial) |
| Pink Floyd — *Signs of Life* | `01:30–01:45` | `15.00 s` | Int16, 2 ch, 44.1 kHz | `2,646,000` | No (commercial) |
| Bonobo — *Sleepy Seven* | `00:45–01:00` | `15.00 s` | Int16, 2 ch, 44.1 kHz | `2,646,000` | No (commercial) |
| Infected Mushroom — *Never Mind* | `01:00–01:15` | `15.00 s` | Int16, 2 ch, 44.1 kHz | `2,646,000` | No (commercial) |
| DragonForce — *Through the Fire and Flames* | `01:00–01:15` | `15.00 s` | Int16, 2 ch, 44.1 kHz | `2,646,000` | No (commercial) |
| Radiohead — *Daydreaming* | `01:00–01:15` | `15.00 s` | Int16, 2 ch, 44.1 kHz | `2,646,000` | No (commercial) |
| Emancipator — *Minor Cause* | `00:45–01:00` | `15.00 s` | Int16, 2 ch, 44.1 kHz | `2,646,000` | No (commercial) |
| Blind Guardian — *Deliver Us from Evil* | `00:45–01:00` | `15.00 s` | Int24, 2 ch, 48.0 kHz | `4,320,000` | No (commercial) |
| *Decode throughput:* Dream Theater — *A Change of Seasons* | `00:30–03:30` | `180.00 s` | Int16, 2 ch, 44.1 kHz | `31,752,000` | No (commercial) |

</details>

### 2. Reproducible Synthetic Corpus (`tests/generate_test_wavs.py`, 18 Files, `3,730,860` B PCM)

Anyone with `ffmpeg` on `PATH` can reproduce all TAK-X, TAK 2.3.3 compatibility, FLAC, and WavPack rows below directly from the repository (18 stereo 44.1 kHz files covering 8/16/24-bit across `sine`, `silence`, `noise`, `long`, `short`, and `impulse`). Reproducing the two Reference TAK rows and the `vs Ref TAK -p4m` column additionally requires Thomas Becker's `Takc.exe` (`--ref-takc <path>` or `TAKC_EXE`); when `Takc.exe` is absent, `tools/benchmark.py` automatically omits those rows and column.

```sh
python tests/generate_test_wavs.py
python tools/benchmark.py --dir test_matrix --glob "44100_2ch_*_*.wav" --presets full --skip-decode
```

| Codec | Corpus Size (Bytes) | Ratio (% PCM) | vs Ref TAK `-p4m` | vs FLAC `-8` (FFmpeg) | Encode Speed |
| :--- | ---: | ---: | ---: | ---: | ---: |
| TAK-X v2.1 `-p4m` | `178,771` | `4.79%` | `-9.64 pp` | `-13.53 pp` | `0.2x` RT |
| TAK-X v2.1 `-p3` | `216,007` | `5.79%` | `-8.64 pp` | `-12.53 pp` | `1.0x` RT |
| TAK-X v2.1 `-p2` | `262,621` | `7.04%` | `-7.39 pp` | `-11.28 pp` | `4.0x` RT |
| TAK-X v2.1 `-p1` | `267,568` | `7.17%` | `-7.26 pp` | `-11.15 pp` | `13.9x` RT |
| TAKX (TAK 2.3.3 mode) `-p4m` | `444,695` | `11.92%` | `-2.51 pp` | `-6.40 pp` | `1.7x` RT |
| TAKX (TAK 2.3.3 mode) `-p2` | `474,491` | `12.72%` | `-1.71 pp` | `-5.60 pp` | `3.5x` RT |
| TAK-X v2.1 `-p0` | `500,957` | `13.43%` | `-1.00 pp` | `-4.89 pp` | `49.5x` RT |
| Reference TAK 2.3.3 `-p4m` | `538,345` | `14.43%` | `0.00 pp` | `-3.89 pp` | `30.9x` RT |
| Reference TAK 2.3.3 `-p2` | `544,872` | `14.60%` | `+0.17 pp` | `-3.71 pp` | `40.8x` RT |
| FLAC `-8` (FFmpeg) | `683,441` | `18.32%` | `+3.89 pp` | `0.00 pp` | `17.2x` RT |
| WavPack `-hh` (FFmpeg) | `788,188` | `21.13%` | `+6.70 pp` | `+2.81 pp` | `2.9x` RT |

> **Note:** Synthetic test signals (`sine`, `silence`, `impulse`) are far more predictable than recorded music, and exact byte totals on the three `noise` files vary slightly between `generate_test_wavs.py` runs because FFmpeg's `anoisesrc` filter is unseeded. Decode timing is omitted here (`--skip-decode`) because decoding 18 short files (`0.05–5.0 s`) measures per-process startup overhead rather than decoder throughput; pass `--long <track.wav>` (as in Table 1) to measure steady-state decode speed on a single longer track.

### 3. Extended Mastering & High-Resolution Formats (Deterministic Synthetic Corpus)

Reproduce directly with:

```sh
python tools/benchmark.py --extended
```

| Format | TAK-X v2.1 `-p2` | TAK-X v2.1 `-p4` | WavPack `-hh` (FFmpeg) | FLAC `-8` (FFmpeg) | TAK 2.3.3 |
| :--- | ---: | ---: | ---: | ---: | :---: |
| 32-bit Integer PCM (24->32 DAW) | `51.16%` | **`50.87%`** | `52.41%` | `54.74%` | Unsupported |
| 32-bit IEEE Float (DAW stem) | `51.16%` | **`50.88%`** | `52.41%` | Unsupported | Unsupported |
| 32-bit IEEE Float (`+3 dB` >0 dBFS) | `61.84%` | **`61.54%`** | `63.14%` | Unsupported | Unsupported |
| 64-bit IEEE Double (DAW stem) | `25.58%` | **`25.44%`** | Unsupported | Unsupported | Unsupported |
| 64-bit IEEE Double (`+3 dB` 53-bit) | `76.23%` | **`76.08%`** | Unsupported | Unsupported | Unsupported |
| 16-Channel 48 kHz Multitrack | `65.88%` | **`65.72%`** | `68.56%` | Unsupported (`>8 ch`) | Unsupported |
| 384 kHz 24-bit Stereo | `60.20%` | **`59.55%`** | `62.00%` | `62.09%` | Unsupported |

---

## Supported Multi-Format CLI Matrix

Run `takc --formats` at any time to display the built-in format table.

| Category | Formats / Extensions | Backend | `.tak` (TAK 2.3.3) | `.takx` (TAK-X v2.1) |
| :--- | :--- | :--- | :---: | :---: |
| **Native TAK Family** | `.tak` (`+ .takc`), `.takx` (`+ .takxc`) | Built-in C++20 | R / W / Cross | R / W / Cross |
| **Uncompressed / Broadcast** | `.wav`, `.rf64`, `.w64`, `.aiff`, `.aifc`, `.caf`, `.au`, `.raw` | Built-in C++20 | `8/16/24`-bit (`--pcm-bits` for `32/f32/f64`) | Exact `Int8..32`, `Float32`, `Float64` |
| **Lossless Codecs** | `.flac` (RFC 9639, `8/16/24/32`-bit) | Built-in C++20 + FFmpeg | Bidirectional R / W | Bidirectional R / W |
| **Lossless Codecs** | `.wv` (WavPack incl. `Float32`), `.m4a`/`.alac` (ALAC), `.tta` | FFmpeg bridge | Bidirectional R / W | Bidirectional R / W |
| **Lossless Inputs** | `.ape` (Monkey's Audio), `.shn`, `.mlp`, `.thd` | FFmpeg bridge | Encode -> `.tak` | Encode -> `.takx` |
| **Native Lossy Codecs** | `.qoa` (Quite OK Audio), `.ulaw`, `.alaw`, WAV/AIFC/AU `G.711` & `IMA`/`MS-ADPCM` | Built-in C++20 | Bidirectional R / W | Bidirectional R / W |
| **Perceptual Lossy Codecs** | `.mp3`, `.opus`, `.ogg`, `.aac`, `.m4a -oc=aac`, `.ac3`, `.eac3`, `.mp2`, `.wma` | FFmpeg bridge | Bidirectional R / W | Bidirectional R / W |

> **Note:** Built-in Tier-1 codecs (`WAV`, `RF64`, `Wave64`, `AIFF`/`AIFC`, `CAF`, `AU`, `Raw`, `FLAC`, `QOA`, `G.711`, `ADPCM`, `TAK`, `TAK-X`) work with **zero external dependencies** (`--backend=native`). Tier-2 codecs invoke `ffmpeg`/`ffprobe` directly via OS process APIs (`CreateProcessW` / `execvp`, never a shell) when `ffmpeg` is present on `PATH`.

---

## Building

Requires CMake `>= 3.16` and a C++20 compiler (`g++`, `clang++`, or MSVC).

### CI-Verified Platforms & Compilers

Every target below is compiled with `-Wall -Wextra -Wpedantic` (or `/W4` on MSVC) and tested via CTest in [.github/workflows/ci.yml](.github/workflows/ci.yml):

| Platform | Architecture | Compiler | Verified in CI |
| :--- | :--- | :--- | :--- |
| Linux (`ubuntu-24.04`) | x86-64 | GCC, Clang | Build + CTest + ASan/UBSan fuzzing + Wine `Takc.exe` compat |
| Linux (`ubuntu-24.04-arm`) | ARM64 | GCC | Build + CTest |
| Linux (`ubuntu-24.04`) | x86 (32-bit, `-m32`) | GCC (`g++-multilib`) | Build + CTest |
| macOS (`macos-15`) | ARM64 | Apple Clang | Build + CTest |
| Windows (`windows-2022`) | x64 & x86 (`Win32`) | MSVC | Build + CTest |

### CMake (Recommended)

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
```

The CLI binary is produced at `build/bin/takc` (or `build/bin/Release/takc.exe` on multi-config Visual Studio generators), and the C++20 library consumer example at `build/bin/takx_library_example` (or `build/bin/Release/takx_library_example.exe` on multi-config Visual Studio generators).

### Single-Command Compile (No CMake Required)

```sh
clang++ -std=c++20 -O2 -pthread -Iinclude \
    src/takx/*.cpp src/io/*.cpp src/tak_compat/*.cpp src/cli/*.cpp \
    -o takc
```

(`g++ -std=c++20 -O2 -pthread ...` works identically on Linux.)

### Sanitizer Build (ASan + UBSan)

```sh
cmake -B build_san -DCMAKE_BUILD_TYPE=Debug -DENABLE_SANITIZERS=ON
cmake --build build_san --parallel
ctest --test-dir build_san -V -R "^(cpp_unit_tests|sanitizer_fuzz_suite)$" --output-on-failure
```

---

## Quick-Start Usage

```sh
# Encode TAK-X v2.1 (inferred from .takx extension or -x)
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
| `-x`, `--takx`, `--format=takx` | Use **TAK-X v2.1** format (`.takx` / `.takxc`) |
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
| `-md5`, `-v`, `-fi`, `-wm#`, `-fsl#`, `-ihs`, `-overwrite`, `-q`, `-version` | Checksum, post-encode verify, file info, wave metadata limit, frame limit, streaming length, overwrite, quiet, version |

---

## Using as a C++20 Library

Consume the libraries either from an installed prefix via `find_package(takx CONFIG REQUIRED)` or directly from source via `FetchContent` / `add_subdirectory` (tests, examples, CLI, and install rules default to `OFF` automatically when consumed as a subproject, and can be overridden with `TAKX_BUILD_*` / `TAKX_INSTALL`). Both flows expose identical `takx::` targets and are compiled and executed in CI ([examples/find_package_consumer](examples/find_package_consumer/CMakeLists.txt), [examples/fetchcontent_consumer](examples/fetchcontent_consumer/CMakeLists.txt), and [examples/library_example.cpp](examples/library_example.cpp)):

```cmake
# Installed package (after `cmake --install build --prefix /path/to/prefix`):
find_package(takx CONFIG REQUIRED)
target_link_libraries(your_app PRIVATE takx::takx_core takx::tak_io)

# Or via FetchContent / add_subdirectory (same takx:: target names):
# FetchContent_Declare(takx_audio_codec GIT_REPOSITORY https://github.com/mkduncan/TAKX-Audio-Codec.git GIT_TAG v2.1.1)
# FetchContent_MakeAvailable(takx_audio_codec)
# target_link_libraries(your_app PRIVATE takx::takx_core takx::tak_io)
# Optional TAK 2.3.3 compatibility targets: takx::takdec_core takx::takenc_core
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

> **Licensing note for library consumers:** In the current CMake build, `takx_core` and `tak_io` link `takenc_core` (`LGPL-2.1-or-later`), so binaries linking those targets are subject to GNU LGPL-2.1-or-later. See [License & Relationship to TAK](#license--relationship-to-tak).

---

## Verification

Run every registered local CTest target (all 11 targets when `ffmpeg` and `TAKX_BUILD_EXAMPLES=ON` are present):

```sh
ctest --test-dir build -C Release --output-on-failure
```

Run the cross-platform Python verification runner (works identically on Windows PowerShell/cmd, Linux, and macOS, inside an isolated temporary directory):

```sh
python tests/run_all.py
```

Or run the POSIX shell runner:

```sh
sh tests/run_all.sh
```

Run the ASan + UBSan hostile fuzzing suite on a sanitizer build (either via CTest or directly):

```sh
ctest --test-dir build_san -V -R "^(cpp_unit_tests|sanitizer_fuzz_suite)$" --output-on-failure
python tests/test_sanitizers.py build_san/bin/takc
```

### Verification Suite Inventory (Measured Check Counts)

Every test script prints a `SUMMARY [<suite>]: PASS=..., FAIL=..., TOTAL=...` line reporting its executed check count:

| Suite | Executed Checks | Where It Runs | Coverage |
| :--- | ---: | :--- | :--- |
| `tests/unit/` (`cpp_unit_tests`) | `20` | CTest (`ci.yml` + sanitizers) | C++20 unit tests: rANS modes/tables, predictors/NLMS/decorr, BitStream/CRC-24, malformed headers & SeekTables |
| `tests/test_conformance.py` | `52` | CTest (`ci.yml`) | Normative TAK-X (TKX2/TKXC) vectors: Int8..32, Float32/64 special bits, 6ch, hybrid, `--seek`, malformed rejection |
| `tests/test_takx.py` | `67` | CTest (`ci.yml`) | TAK-X v2/v2.1 `Int8..32`, `Float32/64` (incl. NaN/Inf/`-0.0`), 16 ch, 384 kHz, RF64, `--seek`, hybrid `.takxc`, pipes, corruption |
| `tests/test_multiformat.py` | `60` (`41` native-only) | CTest (`ci.yml`) | Native FLAC/QOA/G.711/ADPCM/containers, `.tak` <-> `.takx` tags, pipes + 19 FFmpeg bridge lossless/lossy checks |
| `tests/test_decorrelation_fixtures.py` | `4` | CTest (`ci.yml`) | Reference `Takc.exe` MD5 parity on stereo decorrelation modes 4–7 beyond `int16` |
| `tests/test_loud_stereo.py` | `36` (`48` with `Takc.exe`) | CTest (`ci.yml`) + `matrix_compat.yml` | High-amplitude 16/24-bit stereo decorrelation regression across presets `-p0`/`-p2`/`-p4` |
| `tests/test_roundtrip.py` | `810` | CTest (`ci.yml`) | TAK 2.3.3 self round-trip across 5 sample rates × 3 ch configs (`1`/`2`/`6` ch) × 3 bit depths × 6 signals × 3 presets |
| `tests/test_decoder_matrix.py` | `270` | `matrix_compat.yml` (CTest w/ `TAKC_EXE`) | Reference `Takc.exe` encode -> `takc` decode bit-exact PCM & header check |
| `tests/test_encoder_matrix.py` | `810` | `matrix_compat.yml` (CTest w/ `TAKC_EXE`) | `takc` encode (`-p0`/`-p2`/`-p4`) -> Reference `Takc.exe` decode bit-exact check |
| `tests/takdecomp_matrix.sh` | `65` | `matrix_compat.yml` | Reference `Takc.exe` cross-check, CRC/MD5 corruption rejection, `-v`, `-fi`, `-ihs`, empty-input rejection |
| `tests/test_sanitizers.py` | `26` (`189` fuzz streams) | CTest (`ci.yml` sanitizers job) | ASan + UBSan edge cases, truncation cuts, and CRC-recomputed bit-flip mutations across TAK-X & native parsers |
| `examples/library_example.cpp` | `1` | CTest (`ci.yml` + consumer jobs) | C++20 `takx::takx_core` + `takx::tak_io` encode/inspect/decode round-trip (CTest, `find_package`, `FetchContent`) |

- **CI log visibility:** `Linux x64 (GCC)` runs `ctest -V` so every local suite's `SUMMARY [...]` line appears directly in the CI log; `Windows x64 (MSVC)` additionally runs `python tests/run_all.py --quick`; `Linux ASan + UBSan Fuzzing (Clang)` runs `ctest -V -R "^(cpp_unit_tests|sanitizer_fuzz_suite)$"`; dedicated CI jobs verify `find_package(takx CONFIG)`, `FetchContent`, `clang-format`, `clang-tidy`, `tools/check_docs.py`, and CodeQL; and `TAK 2.3.3 Reference Compatibility` runs all four reference suites under Wine against SHA-256-pinned `Takc.exe` 2.3.3.
- **Optional CTest suites locally:** configuring with `-DENABLE_SANITIZERS=ON` registers `sanitizer_fuzz_suite`; configuring with `-DTAKC_REFERENCE_EXE=/path/to/Takc.exe` (or `TAKC_EXE` in the environment) alongside `ffmpeg` registers `decoder_matrix_suite` and `encoder_matrix_suite`.

---

## Repository Structure

```text
.
├── CMakeLists.txt              # C++20 CMake build, CTest registration, example, & install rules
├── LICENSE                     # MIT License (original TAKX Audio Codec source files)
├── LICENSE-LGPL-2.1            # GNU LGPL v2.1 (TAK 2.3.3 compatibility core & combined binaries)
├── NOTICE                      # Per-component licensing, link-time effect, & TAK relationship
├── CHANGELOG.md                # Release history
├── CONTRIBUTING.md             # Contributor workflow, style, & bit-exactness rules
├── SECURITY.md                 # Untrusted bitstream threat model & vulnerability reporting
├── .github/workflows/          # CI build/test/sanitizer matrix, TAK 2.3.3 compat, & release workflow
├── cmake/                      # CMake package config template (`takxConfig.cmake.in`)
├── docs/
│   ├── TAKX_FORMAT.md          # Normative TAK-X v2 / v2.1 (TKX2 / TKXC) format specification
│   ├── TAK_FORMAT.md           # TAK 2.3.3 format implementation notes (LGPL-2.1-or-later)
│   ├── EXPERIMENTS.md          # Numbered compression & performance experiment log
│   └── assets/                 # Generated light/dark SVG + PNG benchmark charts & JSON data
├── examples/
│   ├── library_example.cpp     # C++20 library consumer example (compiled & run by CI)
│   ├── find_package_consumer/  # Installed `find_package(takx CONFIG)` consumer test
│   └── fetchcontent_consumer/  # `FetchContent` consumer & top-level gating test
├── include/
│   ├── takx/                   # TAK-X public headers + version.hpp single source of truth (MIT)
│   ├── tak_io/                 # Multi-format transcoder public header (MIT)
│   ├── tak_encoder/            # TAK 2.3.3 encoder, MD5, psychoacoustic, & worker pool headers (LGPL-2.1+)
│   └── tak_decoder/            # TAK 2.3.3 decoder, SIMD, & seek headers (LGPL-2.1+)
├── src/
│   ├── takx/                   # TAK-X predictor, Huber-NLMS, LTP, OMP, rANS codec (MIT)
│   ├── io/                     # Built-in FLAC/QOA/G.711/ADPCM/containers + FFmpeg bridge (MIT)
│   ├── tak_compat/             # TAK 2.3.3 encoder & decoder compatibility core (LGPL-2.1+)
│   └── cli/                    # Unified `takc` CLI front-end (LGPL-2.1+)
├── tests/
│   ├── unit/                   # Zero-dependency C++20 unit tests (`takx_unit_tests`)
│   ├── conformance/            # Normative TAK-X valid/invalid vectors & manifest.json
│   ├── run_all.py              # Cross-platform Python verification runner (Windows/Linux/macOS)
│   ├── run_all.sh              # POSIX shell verification runner
│   └── ...                     # TAK-X, conformance, multi-format, sanitizer, & reference suites
└── tools/
    ├── benchmark.py            # Reproducible compression & decode throughput benchmark script
    ├── generate_chart.py       # Light/dark SVG & PNG benchmark chart generator
    ├── check_docs.py           # Benchmark math, version, chart, fixture, & SPDX drift checker
    └── trace_bits.py           # TAK bitstream bit-budget analyzer
```

---

## Limitations

- **ARM64 SIMD coverage:** NEON accelerates only 4 helper kernels in `include/tak_decoder/simd_dot.hpp` (`dot_i16`, autocorrelation, and two Burg helpers). TAK-X decoding, decorrelation FIR, Huber-NLMS, and PCM packing run scalar C++20 on ARM64, so ARM64 decode throughput is lower than AVX2 x86-64.
- **High-preset encode speed:** Maximum-compression presets (`-p3` at `0.8x` RT and `-p4m` at `0.2x` RT on the studio corpus) prioritize compression ratio over encoding speed and are much slower than Reference `Takc.exe` (`60.9x` RT at `-p4m`) or `FLAC -8 (FFmpeg)` (`72.2x` RT). Use `-p0` (`115.9x` RT) or `-p1` (`9.5x` RT) for fast encoding.
- **Format ecosystem:** `.takx` (`TKX2`) is a custom format supported only by this codebase; no third-party audio player or upstream FFmpeg demuxer/decoder reads `.takx`.
- **Optional runtime FFmpeg dependency:** Built-in Tier-1 codecs (`--backend=native`) need no external tools, but Tier-2 formats (`WavPack`, `ALAC`, `TTA`, `APE`, `MP3`, `Opus`, `Vorbis`, `AAC`, `AC-3`, `E-AC-3`, `MP2`, `WMA`) require `ffmpeg` and `ffprobe` on `PATH` at runtime.
- **Library license coupling:** Although `src/takx/` and `src/io/` are MIT-licensed sources, the current CMake `takx_core` and `tak_io` targets link `takenc_core` (`LGPL-2.1-or-later`) for MD5, psychoacoustics, and the worker pool. They are not yet standalone MIT static libraries.
- **TAK 2.3.3 compatibility scope:** Interoperability with Reference `Takc.exe` is verified across standard 8/16/24-bit, 1, 2, and 6 channels, 44.1–192 kHz matrices, decorrelation fixtures, and integrity checks, but because TAK 2.3.3 has no public specification, exhaustive conformance with every undocumented edge case of the proprietary binary is not claimed.
- **Fuzzing scope:** Security testing in CI uses deterministic mutation and truncation fuzzing (`tests/test_sanitizers.py`, 189 streams under ASan+UBSan) rather than continuous coverage-guided fuzzing (e.g., libFuzzer/OSS-Fuzz).

---

## Development Approach

The repository owner designs, specifies, and verifies the codec architecture, bitstream formats, and performance targets, and directs AI coding agents through the implementation. Every code change is validated locally and in CI against automated bit-exactness suites, ASan/UBSan sanitizer checks, reproducible benchmarks, and TAK 2.3.3 reference interoperability tests.

---

## License & Relationship to TAK

### Licensing Layout

GitHub's repository sidebar displays **MIT** because of the root [LICENSE](LICENSE) file, but this repository contains **both MIT and GNU LGPL-2.1-or-later components**:

- **MIT License ([LICENSE](LICENSE))** — covers original TAKX Audio Codec source files carrying `SPDX-License-Identifier: MIT`: `include/takx/`, `src/takx/`, `include/tak_io/`, `src/io/`, `examples/`, `cmake/`, original test/tool suites and generated synthetic fixtures (`tests/unit/`, `tests/conformance/`, `tests/fixtures/wavs/`, `tests/test_conformance.py`, `tests/test_takx.py`, `tests/test_multiformat.py`, `tests/test_sanitizers.py`, `tests/run_all.py`, `tests/run_all.sh`, `tests/takdecomp_matrix.sh`, `tests/damage_tak.py`, `tests/make_wavs.py`, `tests/generate_fixture_wavs.py`, `tests/strip_wave_data.py`, `tests/wav_compare.py`, `tools/benchmark.py`, `tools/generate_chart.py`, `tools/check_docs.py`, `tools/trace_bits.py`), MIT documentation (`README.md`, `docs/TAKX_FORMAT.md`, `docs/EXPERIMENTS.md`, `docs/assets/`, `CHANGELOG.md`, `CONTRIBUTING.md`, `SECURITY.md`), `CMakeLists.txt`, and `.github/workflows/`.
- **GNU LGPL-2.1-or-later ([LICENSE-LGPL-2.1](LICENSE-LGPL-2.1))** — covers `include/tak_decoder/`, `include/tak_encoder/`, `src/tak_compat/`, `src/cli/`, `docs/TAK_FORMAT.md`, and the `Snesnopic/takdecomp` test scripts and fixtures (`tests/generate_test_wavs.py`, `tests/test_decoder_matrix.py`, `tests/test_decorrelation_fixtures.py`, `tests/test_encoder_matrix.py`, `tests/test_loud_stereo.py`, `tests/test_roundtrip.py`, `tests/data/decorrelation/*.tak`), which incorporate and extend code derived from [Snesnopic/takdecomp](https://github.com/Snesnopic/takdecomp) (Copyright (c) 2026 Snesnopic) and FFmpeg's TAK decoder (`libavcodec/tak*`, Copyright (c) 2012, 2015 Paul B Mahol).
- **Effective license of built binaries and CMake targets:**
  - The compiled **`takc` executable** is governed by **GNU LGPL-2.1-or-later**.
  - In the current CMake build, **`takx_core` and `tak_io` link `takenc_core`** and their `.cpp` implementations include LGPL-2.1-or-later headers (`tak_decoder/simd_dot.hpp`, `tak_encoder/md5.hpp`, `tak_encoder/psycho.hpp`, `tak_encoder/worker_pool.hpp`). Any application linking the current CMake `takx_core` or `tak_io` targets is therefore also subject to **GNU LGPL-2.1-or-later**.
  - Reusing the MIT-licensed source files independently under the MIT License requires omitting or replacing those LGPL-2.1-or-later dependencies. See [NOTICE](NOTICE) for full attribution details.

### Relationship to TAK

TAK (*Tom's lossless Audio Kompressor*) is a closed-source audio format created by Thomas Becker with no public specification. This project is an independent, unaffiliated open-source implementation. This repository ships none of Thomas Becker's binaries or SDK files; CI downloads `Takc.exe` at test time for interoperability verification, and the test fixtures in `tests/fixtures/ref/*.tak` are reference streams produced by `Takc.exe`.
