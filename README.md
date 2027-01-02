# TAKX Audio Codec

[![Build & Test](https://github.com/mkduncan/TAKX-Audio-Codec/actions/workflows/ci.yml/badge.svg)](https://github.com/mkduncan/TAKX-Audio-Codec/actions/workflows/ci.yml)
[![TAK 2.3.3 Reference Compatibility](https://github.com/mkduncan/TAKX-Audio-Codec/actions/workflows/matrix_compat.yml/badge.svg)](https://github.com/mkduncan/TAKX-Audio-Codec/actions/workflows/matrix_compat.yml)
[![CodeQL](https://github.com/mkduncan/TAKX-Audio-Codec/actions/workflows/codeql.yml/badge.svg)](https://github.com/mkduncan/TAKX-Audio-Codec/actions/workflows/codeql.yml)
[![Latest Release](https://img.shields.io/github/v/release/mkduncan/TAKX-Audio-Codec)](https://github.com/mkduncan/TAKX-Audio-Codec/releases)
[![Version: 2.20.0](https://img.shields.io/badge/Version-2.20.0-informational.svg)](include/takx/version.hpp)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C.svg)](CMakeLists.txt)
[![License: MIT / LGPL-2.1-or-later](https://img.shields.io/badge/License-MIT%20%2F%20LGPL--2.1--or--later-blue.svg)](NOTICE)

**TAKX Audio Codec** (`takc`) is a zero-dependency C++20 lossless and hybrid audio codec suite implementing **TAK-X** (`.takx`/`.takxc`, [specification](docs/TAKX_FORMAT.md)) alongside an open-source TAK 2.3.3-compatible encoder/decoder and built-in multi-format transcoder. On the public corpus (`6 × 30 s` CC0/PDM tracks, `50,904,000` B PCM, `4c98e48`, `Public Corpus Benchmark` run [`53251762050`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/53251762050)), TAK-X `-p4m` compresses to **44.07%** of PCM (`-0.86 pp` vs Reference TAK 2.3.3 `-p4m`, `-1.96 pp` vs reference `FLAC 1.5.0 -8`, `-0.76 pp` vs Monkey's Audio `13.51` Insane), and its fastest preset `-p0` to **45.64%** (`-0.39 pp` vs `FLAC 1.5.0 -8`). Across two Windows x64 CI timing runs on commit `0c99255` on `AMD EPYC 9V74 80-Core Processor` ([`53263636258`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/53263636258) and [`53263642118`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/53263642118), agreeing within `4.28%` across all 24 ratios), single-threaded TAK-X encodes at `9.49x–9.72x` (`-p0`), `0.14x` (`-p2`), and `0.0207x` (`-p4m`) of `FLAC 1.5.0 -8`, and decodes at `0.85x` (`-p0`), `0.44x` (`-p2`), and `0.24x` (`-p4m`) of `FLAC 1.5.0 -8` (see [Windows CI speed ratios](#encode--decode-speed-ratios-vs-flac--8-and-reference-tak-233-ci-windows-x64)).

---

## Key Features

- **TAK-X v2.1 Compression (`TKX2`)**
  - Bit-exact `Int8`, `Int16`, `Int24`, `Int32`, `Float32`, and `Float64` PCM (preserving `-0.0`, subnormals, `±Inf`, arbitrary NaN payloads, and `>0 dBFS` peaks).
  - `1..32` channels, `1..768 kHz` sample rates, RIFF WAV & EBU RF64 (`>4 GiB`) whole-file archival, IEEE CRC-32 per chunk, canonical PCM MD5, native UTF-8 `TagMeta`, and delta-packed 6-byte O(1) 64-bit `SeekTable`.
  - **Predictor stack**: Q13/Q15 companded PARCOR & Direct Q15 dense LPC (`<= 252` taps) fitted via Levinson, Closed-Loop Quantized Burg, and causal Covariance Cholesky IRLS-L1; hard-clipping `RangeClamp`; up to 16 DP variable-boundary subframes; fractional-delay LTP & greedy OMP Sparse LPC; **Cascaded Block-Tiled Division-Free Q15 Huber-NLMS** (`0..4` stages, `16..512` temporal + `32/64` non-causal cross-channel taps, `B in {1, 4, 8}`, AVX2 and ARM64 NEON bit-identical to scalar); pre-whitened IRLS-L1 stereo FIR up to **31 taps** + multichannel spanning forest.
  - **Mode 5 `FastRans16` entropy coding**: 4-way interleaved 32-bit rANS with 16-bit renormalization, branchless Mag+Sign decoding, 8 KiB L1-resident LUTs (`8` GGD shapes $\beta \in [0.65, 2.35]$ $\times$ `24` 1/8-octave scales, `M = 2048`), Viterbi-DP partition lengths `{16, 32, 64, 128}`, and causal/cross-channel volatility modulation.
  - Optional psychoacoustic lossy (`-lossy0..5`) and hybrid lossless restoration sidecar (`.takxc` / `"TKXC"`) with synchronized O(1) `--seek`.
- **TAK 2.3.3 Compatibility (`tBaK`)**
  - Selectable via `.tak` extension or `-tak` / `--compat` / `--format=tak`; auto-detected on files and binary `stdin` (`-`) pipes by magic bytes.
  - Cross-checked in CI (Linux + Wine) against Thomas Becker's reference `Takc.exe` 2.3.3 binary across 8/16/24-bit, 1/2/6-channel, 44.1–192 kHz matrices (see [`docs/VERIFICATION.md`](docs/VERIFICATION.md)).
- **SIMD & Threading Coverage**
  - **x86-64 & x86 32-bit**: runtime CPUID-dispatched AVX2 (plus FMA for TAK 2.3.3; TAK-X double kernels use non-contracted AVX2 ordered reductions matching scalar bit-for-bit) plus SSE2 (with portable scalar fallback on pre-SSE2 32-bit x86) across LPC reconstruction, forward `i16`/`i32` LPC residuals, IRLS covariance/decorrelation, decorrelation FIR, Huber-NLMS, residual calculation, autocorrelation/FFT/Burg, and PCM packing.
  - **ARM64 (NEON)**: runtime `TAKX_DISABLE_SIMD`-respecting NEON kernels bit-identical to scalar across TAK-X LPC synthesis (`lpc_inv_i16_neon`, `lpc_inv_i32_neon` in [takx_lpc.cpp](src/takx/takx_lpc.cpp), dispatched from [takx_subframe.cpp](src/takx/takx_subframe.cpp)), forward `i16`/`i32` residual (`lpc_fwd_i16_neon`, `lpc_fwd_i32_neon`), non-contracted double IRLS residual/Gram accumulation (`irls_eval_err_neon`, `irls_accum_gram_neon`), non-contracted radix-2 FFT autocorrelation butterfly (`radix2_fft_stage_neon`), decorrelation FIR (`apply_edge_fir_body_neon` in [takx_decorrelate.cpp](src/takx/takx_decorrelate.cpp)), legacy 64-tap NLMS decode (`run_nlms_decode_neon`), Cascaded Huber-NLMS (`run_huber_nlms_neon_16_b1`, `run_huber_nlms_neon_core` in [takx_nlms.cpp](src/takx/takx_nlms.cpp), `B in {1, 4, 8}`, temporal `16..512` and cross-channel `32/64` taps), and resumable Huber-NLMS encode range (`run_huber_nlms_encode_range_neon_16_b1`, `run_huber_nlms_encode_range_neon_core`), little-endian PCM packing (`Int16` mono/stereo, `Int24` stereo, `Int32` stereo in [takx_codec.cpp](src/takx/takx_codec.cpp)), non-contracted double autocorrelation/Burg estimation ([simd_primitives.hpp](include/takx/simd_primitives.hpp)), and TAK 2.3.3 `dot_i16_neon` & `Int16` mono/stereo PCM packing ([simd_dot.hpp](include/tak_decoder/simd_dot.hpp)). Paths that remain scalar on ARM64 are itemized under [Limitations](#limitations).
  - **Multi-threading**: persistent bounded-queue worker pool (`-tn#`) parallelizes encoding and decoding in both TAK 2.3.3 and TAK-X modes with deterministic byte-identical output across thread counts.
- **Zero Compile-Time Third-Party Dependencies**
  - Links only the C++20 standard library and OS threads (`Threads::Threads`). Enforces zero compiler warnings via `-DTAKX_WERROR=ON` (`-Werror` / `/WX`) across all 7 CI-verified platform/compiler targets in [`.github/workflows/ci.yml`](.github/workflows/ci.yml).

---

## Benchmarks

### Public Reproducible Corpus (CI, 6 × 30 s CC0/PDM Tracks, `50,904,000` B PCM)

The table below is measured reproducibly on GitHub Actions (`ubuntu-24.04`) by [`.github/workflows/bench.yml`](.github/workflows/bench.yml) and [`tools/bench_public.py`](tools/bench_public.py) using [`tools/public_corpus.json`](tools/public_corpus.json). Source FLAC files, extracted 30 s WAV excerpts, and comparison tools (`FLAC 1.5.0`, `WavPack 5.9.0`, `Monkey's Audio 13.51`, `TAK 2.3.3` via Wine, and `HALAC 1.9.9` via Wine) are pinned by SHA-256, and every decoded output is verified bit-exact against its source WAV. Compressed byte counts are deterministic ([`docs/assets/benchmark_public.json`](docs/assets/benchmark_public.json), SHA-256 `f50a714fdfcc1c486b2f8eee25e68afbb309d594a6ed1bef25467c5c3bbca651`, full 18-codec passing run [`53251762050`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/53251762050) on `4c98e48`); `.github/workflows/bench.yml` enforces both byte-exact drift (`--compare`) and per-track TAK-X preset monotonicity (`--check-monotonic`), while [`tools/check_docs.py`](tools/check_docs.py) fails CI if this table drifts from that JSON. No absolute wall-clock timings from hosted CI runners are reported.

<!-- PUBLIC_BENCH_TABLE_START -->
| Codec | Corpus Size (Bytes) | Ratio (% PCM) | vs Ref TAK `-p4m` | vs FLAC `-8` |
| :--- | ---: | ---: | ---: | ---: |
| **TAK-X v2.1 `-p4m`** | **`22,431,799`** | **`44.07%`** | **`-0.86 pp`** | **`-1.96 pp`** |
| TAK-X v2.1 `-p4` | `22,514,087` | `44.23%` | `-0.69 pp` | `-1.80 pp` |
| TAK-X v2.1 `-p3` | `22,532,456` | `44.26%` | `-0.66 pp` | `-1.76 pp` |
| TAKX (TAK 2.3.3 mode) `-p4m` | `22,662,721` | `44.52%` | `-0.40 pp` | `-1.51 pp` |
| TAK-X v2.1 `-p2` | `22,702,752` | `44.60%` | `-0.32 pp` | `-1.43 pp` |
| Monkey's Audio 13.51 Insane (`-c5000`) | `22,821,004` | `44.83%` | `-0.09 pp` | `-1.20 pp` |
| Monkey's Audio 13.51 Extra High (`-c4000`) | `22,850,956` | `44.89%` | `-0.03 pp` | `-1.14 pp` |
| Reference TAK 2.3.3 `-p4m` | `22,867,273` | `44.92%` | `0.00 pp` | `-1.10 pp` |
| TAK-X v2.1 `-p1` | `22,932,905` | `45.05%` | `+0.13 pp` | `-0.98 pp` |
| TAKX (TAK 2.3.3 mode) `-p2` | `22,974,403` | `45.13%` | `+0.21 pp` | `-0.89 pp` |
| HALAC 1.9.9 `-6` | `23,092,859` | `45.37%` | `+0.44 pp` | `-0.66 pp` |
| Reference TAK 2.3.3 `-p2` | `23,195,553` | `45.57%` | `+0.64 pp` | `-0.46 pp` |
| TAK-X v2.1 `-p0` | `23,230,077` | `45.64%` | `+0.71 pp` | `-0.39 pp` |
| WavPack 5.9.0 `-hhx4` | `23,377,048` | `45.92%` | `+1.00 pp` | `-0.10 pp` |
| FLAC 1.5.0 `-8pe` | `23,409,981` | `45.99%` | `+1.07 pp` | `-0.04 pp` |
| FLAC 1.5.0 `-8` | `23,429,677` | `46.03%` | `+1.10 pp` | `0.00 pp` |
| WavPack 5.9.0 `-hh` | `24,568,414` | `48.26%` | `+3.34 pp` | `+2.24 pp` |
| HALAC 1.9.9 `-0` (fast preset vs `-p0`) | `26,029,298` | `51.13%` | `+6.21 pp` | `+5.11 pp` |
<!-- PUBLIC_BENCH_TABLE_END -->

> **Comparison tool scope & excluded codecs:**
> - **MPEG-4 ALS RM23:** Dropped — ISO/IEC 14496-5 reference software grants copyright only for hardware or software products claiming conformance to the MPEG-4 Audio standards (`"Copyright is not released for non MPEG-4 Audio conforming products"`).
> - **OptimFROG 5.100:** Dropped — `losslessaudio.org/License.php` states `"Please do not directly link to the Release Packages on the OptimFROG website, but instead link to the main OptimFROG download page"`, and automated GitHub-hosted runner fetches returned a 7,298-byte non-archive response (see [`docs/VERIFICATION.md`](docs/VERIFICATION.md), Decision 10). Optional `--ofr` support remains in `tools/bench_public.py` for local manual downloads.

<details>
<summary><strong>Public Corpus Manifest (6 × 30.00 s CC0 / Public Domain Mark 1.0 excerpts = 180.00 s, 50,904,000 B PCM)</strong></summary>

| ID | Work | Collection & Licence | Excerpt Window | Format | PCM Bytes |
| :--- | :--- | :--- | :---: | :--- | ---: |
| `01_chopin_cello_sonata_scherzo_16b_44k` | Chopin: Cello Sonata in G Minor, Op. 65 - II. Scherzo | Musopen Complete Chopin (`CC0-1.0`) | `30–60 s` | Int16, 2 ch, 44.1 kHz | `5,292,000` |
| `02_chopin_etude_op10_12_16b_48k` | Chopin: Etude Op. 10, No. 12 'Revolutionary' | Musopen Complete Chopin (`CC0-1.0`) | `30–60 s` | Int16, 2 ch, 48.0 kHz | `5,760,000` |
| `03_chopin_polonaise_op53_16b_44k` | Chopin: Polonaise in A-flat Major 'Heroique', Op. 53 | Musopen Complete Chopin (`CC0-1.0`) | `60–90 s` | Int16, 2 ch, 44.1 kHz | `5,292,000` |
| `04_mozart_figaro_overture_24b_48k` | Mozart: The Marriage of Figaro Overture | Musopen Collection as FLAC (`PDM-1.0`) | `30–60 s` | Int24, 2 ch, 48.0 kHz | `8,640,000` |
| `05_beethoven_quartet_op18_6_24b_48k` | Beethoven: String Quartet No. 6, Op. 18 No. 6 - I. Allegro con brio | Musopen Collection as FLAC (`PDM-1.0`) | `30–60 s` | Int24, 2 ch, 48.0 kHz | `8,640,000` |
| `06_bach_open_goldberg_var4_24b_96k` | Bach: Open Goldberg Variations, BWV 988 - Variatio 4 (Kimiko Ishizaka) | Open Goldberg Variations (`CC0-1.0`) | `15–45 s` | Int24, 2 ch, 96.0 kHz | `17,280,000` |

</details>

### Public Reproducible Corpus v2 (CI, 20 CC0/PDM Excerpts, `93,840,000` B PCM)

Measured on GitHub Actions (`ubuntu-24.04`) by [`.github/workflows/bench.yml`](.github/workflows/bench.yml) and [`tools/bench_public.py`](tools/bench_public.py) using [`tools/public_corpus_v2.json`](tools/public_corpus_v2.json) (`docs/assets/benchmark_public_v2.json`, SHA-256 `0cfaef28bb2568e39c9f41ba5f9f2e2c6e850fab4eb2036b03d060609308fe0e`, full 18-codec passing run [`53251762050`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/53251762050) on `4c98e48`). Corpus v2 keeps all six v1 excerpts (`Classical (v1)`) unchanged and adds 14 CC0/Public Domain excerpts spanning rock, electronic, jazz, solo voice, speech, mono, 8-bit `11.025 kHz`, `5.1` surround, `32-bit` IEEE float, and `24-bit` `192 kHz` (`380.0 s`, `93,840,000` B total PCM / `90,000,000` B integer PCM). `Unsupported` indicates a tool could not encode or bit-identically decode an input (`Reference TAK 2.3.3` and `FLAC 1.5.0` do not support `32-bit` IEEE float; `Monkey's Audio`, `WavPack`, and `HALAC` support all 20 tracks). Across Corpus v2 on `4c98e48`, TAK-X `-p4m` leads every category row (`45.67%` All Integer, `45.88%` All v2, including 8-bit `33.16%` vs Reference TAK `33.84%`) with zero preset-ladder monotonicity violations (`0/20` tracks) and **zero individual track losses at `-p4m`** against both `Monkey's Audio 13.51 -c5000` and TAK 2.3.3 compat `-p4m` across all 20 tracks (the closest to Monkey's Audio: `07_pat_foley_band_rock_16b_44k`: `1,220,119` vs `1,220,148` B, `-29` B; `14_morgan_23rd_psalm_1919_speech_16b_22k`: `387,984` vs `389,136` B, `-1,152` B; `16_edith_wilson_birmingham_blues_mono_16b_44k`: `580,627` vs `582,660` B, `-2,033` B); lower presets still lose on individual tracks (`-p4` on `07` and `08`; `-p3` on `07` and `08` and `14`). Full results for all 18 codec presets (including TAK-X `-p0`, `-p1`, `-p4`, TAK 2.3.3 compat mode, `MAC -c4000`, `WavPack -hh`, `FLAC -8pe`, and `HALAC -0`) are stored in [`docs/assets/benchmark_public_v2.json`](docs/assets/benchmark_public_v2.json). Both `.github/workflows/bench.yml` and [`tools/check_docs.py`](tools/check_docs.py) fail on drift or preset non-monotonicity, and no hosted-runner wall-clock times are reported.

<!-- PUBLIC_BENCH_V2_TABLE_START -->
| Category | Tracks | PCM Bytes | TAK-X `-p2` | TAK-X `-p3` | TAK-X `-p4m` | Ref TAK `-p4m` | FLAC `-8` | WavPack `-hhx4` | MAC `-c5000` | HALAC `-6` |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Classical (v1) | `6` (16/24b, 2ch, 44.1k-96k) | `50,904,000` | `44.60%` | `44.26%` | **`44.07%`** | `44.92%` | `46.03%` | `45.92%` | `44.83%` | `45.37%` |
| Rock | `2` (16b/2ch/44.1k, 24b/2ch/44.1k) | `6,615,000` | `52.65%` | `52.18%` | **`51.93%`** | `53.19%` | `56.49%` | `55.77%` | `55.79%` | `53.82%` |
| Electronic | `2` (16b/2ch/44.1k, 24b/2ch/48k) | `6,966,000` | `52.07%` | `51.59%` | **`51.11%`** | `55.07%` | `55.16%` | `54.19%` | `53.42%` | `52.90%` |
| Jazz | `2` (16b/2ch/44.1k, 24b/2ch/48k) | `6,966,000` | `45.21%` | `44.93%` | **`44.76%`** | `45.60%` | `48.04%` | `48.79%` | `45.97%` | `46.57%` |
| Solo Voice | `1` (16b/1ch/44.1k) | `1,323,000` | `52.87%` | `52.60%` | **`52.51%`** | `53.07%` | `55.17%` | `54.74%` | `52.94%` | `54.11%` |
| Speech | `2` (16b/1ch/22.05k, 24b/2ch/44.1k) | `4,630,500` | `48.33%` | `48.03%` | **`47.78%`** | `49.97%` | `56.77%` | `55.92%` | `55.16%` | `50.10%` |
| Mono (Jazz/Vocal) | `1` (16b/1ch/44.1k) | `1,323,000` | `44.27%` | `43.99%` | **`43.89%`** | `44.35%` | `45.33%` | `45.31%` | `44.04%` | `45.18%` |
| 8-bit PCM | `1` (8b/1ch/11.025k) | `220,500` | `34.83%` | `33.20%` | **`33.16%`** | `33.84%` | `38.07%` | `39.51%` | `45.41%` | `36.15%` |
| 5.1 Surround | `1` (16b/6ch/44.1k) | `5,292,000` | `49.14%` | `48.74%` | **`48.58%`** | `49.79%` | `51.68%` | `51.90%` | `51.62%` | `50.54%` |
| 32-bit Float | `1` (f32/2ch/48k) | `3,840,000` | `52.37%` | `52.33%` | **`50.79%`** | Unsupported | Unsupported | `53.13%` | `79.96%` | `63.32%` |
| 192 kHz Hi-Res | `1` (24b/1ch/192k) | `5,760,000` | `42.16%` | `42.15%` | **`42.14%`** | `42.37%` | `42.90%` | `43.54%` | `55.52%` | `42.56%` |
| **All Integer Tracks** | `19` (8/16/24b, 1/2/6ch, 11.025k-192k) | `90,000,000` | `46.21%` | `45.88%` | **`45.67%`** | `46.83%` | `48.45%` | `48.33%` | `48.11%` | `47.13%` |
| **All v2 Tracks (incl. float32)** | `20` (8/16/24b+f32, 1/2/6ch, 11.025k-192k) | `93,840,000` | `46.46%` | `46.14%` | **`45.88%`** | Unsupported | Unsupported | `48.52%` | `49.42%` | `47.80%` |
<!-- PUBLIC_BENCH_V2_TABLE_END -->

<details>
<summary><strong>Public Corpus v2 Additional Manifest (14 New CC0 / Public Domain Excerpts; Tracks 01–06 Shared with v1 = 20 Tracks, 380.00 s, 93,840,000 B PCM)</strong></summary>

Tracks `01`–`06` are the exact v1 excerpts listed in the v1 manifest above; every source URL and SHA-256 checksum is pinned in [`tools/public_corpus_v2.json`](tools/public_corpus_v2.json).

| ID | Category | Work | Source Page | Page Licence Statement (Checked `2026-12-12`) | Window | Format | PCM Bytes |
| :--- | :--- | :--- | :--- | :--- | :---: | :--- | ---: |
| `07_pat_foley_band_rock_16b_44k` | Rock | Pat Foley Band: Track 1 (Live at NH Hempfest 2016) | [Archive.org `PatFoleyBand2016-08-26.tcca-flac16`](https://archive.org/details/PatFoleyBand2016-08-26.tcca-flac16) | `Usage: CC0 1.0 Universal (http://creativecommons.org/publicdomain/zero/1.0/)` | `30–45 s` | Int16, 2 ch, 44.1 kHz | `2,646,000` |
| `08_streakin_healys_rock_24b_44k` | Rock | The Streakin' Healys: Struggle in Life (Live at Plew's Brews) | [Archive.org `SH2011-12-10.plews.flac`](https://archive.org/details/SH2011-12-10.plews.flac) | `Usage: CC0 1.0 Universal (http://creativecommons.org/publicdomain/zero/1.0/)` | `20–35 s` | Int24, 2 ch, 44.1 kHz | `3,969,000` |
| `09_togos_mau5tek_electronic_16b_44k` | Electronic | TOGoS: Mau5tek 1801 (version 'cm') | [Archive.org `TOGoS-Mau5tek_1801-cm`](https://archive.org/details/TOGoS-Mau5tek_1801-cm) | `Usage: CC0 1.0 Universal (http://creativecommons.org/publicdomain/zero/1.0/)` | `30–45 s` | Int16, 2 ch, 44.1 kHz | `2,646,000` |
| `10_autocad_our_skies_electronic_24b_48k` | Electronic | AutoCad (mystified): Our Skies 2 | [Archive.org `AutoCad_Logarithm`](https://archive.org/details/AutoCad_Logarithm) | `Usage: Public Domain Mark 1.0 (http://creativecommons.org/publicdomain/mark/1.0/)` | `30–45 s` | Int24, 2 ch, 48.0 kHz | `4,320,000` |
| `11_duo_de_saxos_jazz_16b_44k` | Jazz | Pelayo F. Arrizabalaga & Agusti Martinez: Duo de saxos 03 | [Archive.org `hr067`](https://archive.org/details/hr067) | `Usage: CC0 1.0 Universal (http://creativecommons.org/publicdomain/zero/1.0/)` | `20–35 s` | Int16, 2 ch, 44.1 kHz | `2,646,000` |
| `12_thomas_park_jazz_funk_24b_48k` | Jazz | Thomas Park: 20 Jazz Funk Hits — Winter a2 | [Archive.org `20JazzFunkHits`](https://archive.org/details/20JazzFunkHits) | `Usage: Public Domain Mark 1.0 (http://creativecommons.org/publicdomain/mark/1.0/)` | `30–45 s` | Int24, 2 ch, 48.0 kHz | `4,320,000` |
| `13_courtney_odom_solo_voice_16b_44k` | Solo Voice | Courtney Odom: A Word to No One (120 bpm, solo a cappella) | [Archive.org `femaleacapellavocals`](https://archive.org/details/femaleacapellavocals) | `Usage: CC0 1.0 Universal (http://creativecommons.org/publicdomain/zero/1.0/)` | `15–30 s` | Int16, 1 ch, 44.1 kHz | `1,323,000` |
| `14_morgan_23rd_psalm_1919_speech_16b_22k` | Speech | Rev. William H. Morgan: Recital of the 23rd Psalm (1919) | [Archive.org `RecitalOfThe23rdPsalmFrom1919`](https://archive.org/details/RecitalOfThe23rdPsalmFrom1919) | `Usage: Public Domain Mark 1.0 (http://creativecommons.org/publicdomain/mark/1.0/)` | `10–25 s` | Int16, 1 ch, 22.05 kHz | `661,500` |
| `15_proverbs2_speech_24b_44k` | Speech | Proverbs Bible Reading: Proverbs Chapter 2 | [Archive.org `ProverbsBibleReading`](https://archive.org/details/ProverbsBibleReading) | `Usage: CC0 1.0 Universal (http://creativecommons.org/publicdomain/zero/1.0/)` | `15–30 s` | Int24, 2 ch, 44.1 kHz | `3,969,000` |
| `16_edith_wilson_birmingham_blues_mono_16b_44k` | Mono (Jazz/Vocal) | Edith Wilson & The Original Jazz Hounds: Birmingham Blues (1922) | [Archive.org `birmingham-blues`](https://archive.org/details/birmingham-blues) | `Usage: CC0 1.0 Universal (https://creativecommons.org/publicdomain/zero/1.0/)` | `15–30 s` | Int16, 1 ch, 44.1 kHz | `1,323,000` |
| `17_apollo11_small_step_8b_11k` | 8-bit PCM | Apollo 11: Neil Armstrong 'One Small Step' (NASA, 1969) | [Wikimedia Commons `File:Neil_Armstrong_small_step.wav`](https://commons.wikimedia.org/wiki/File:Neil_Armstrong_small_step.wav) | `Licensing: Public domain` — *"This file is in the public domain in the United States because it was solely created by NASA."* (`Template:PD-USGov-NASA`) | `1–21 s` | Int8, 1 ch, 11.025 kHz | `220,500` |
| `18_loschoperationen_pensassent_51_16b_44k` | 5.1 Surround | Loschoperationen: Pensassent (5.1 Surround) | [Archive.org `balsamowachmy_5.1`](https://archive.org/details/balsamowachmy_5.1) | `Usage: CC0 1.0 Universal (http://creativecommons.org/publicdomain/zero/1.0/)` | `20–30 s` | Int16, 6 ch, 44.1 kHz | `5,292,000` |
| `19_amsterdam_tram_float32_48k` | 32-bit Float | Amsterdam Field Recordings: Tram With Bell and Pulling Away | [Archive.org `AmsterdamFieldRecordings`](https://archive.org/details/AmsterdamFieldRecordings) | `Usage: CC0 1.0 Universal (http://creativecommons.org/publicdomain/zero/1.0/)` | `2–12 s` | Float32, 2 ch, 48.0 kHz | `3,840,000` |
| `20_aristotle_winds_192k_24b` | 192 kHz Hi-Res | Aristotle: The Situations and Names of Winds (LibriVox) | [Archive.org `ventorumsitus`](https://archive.org/details/ventorumsitus) | `Usage: Public Domain Mark 1.0 (http://creativecommons.org/publicdomain/mark/1.0/)` | `15–25 s` | Int24, 1 ch, 192.0 kHz | `5,760,000` |

</details>

---

### Encode & Decode Speed Ratios vs FLAC -8 and Reference TAK 2.3.3 (CI, Windows x64)

Measured on GitHub Actions (`windows-2025`) by [`.github/workflows/competitor_timing.yml`](.github/workflows/competitor_timing.yml) and [`tools/bench_competitor_timing.py`](tools/bench_competitor_timing.py) over Public Corpus v1 (`6 × 30 s`, `50,904,000` B PCM) on commit `0c99255` of 2.20.0 across two independent runs on the same CPU model (`AMD EPYC 9V74 80-Core Processor`): Run 1 ([`53263636258`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/53263636258), [`docs/assets/competitor_timing_win64_run1.json`](docs/assets/competitor_timing_win64_run1.json)) and Run 2 ([`53263642118`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/53263642118), [`docs/assets/competitor_timing_win64_run2.json`](docs/assets/competitor_timing_win64_run2.json)). Both runs verified bit-exact decoded PCM and identical compressed byte totals (`takx_p0` `23,230,077` B, `takx_p2` `22,702,752` B, `takx_p4m` `22,431,799` B, `ref_tak_p0` `24,386,711` B, `ref_tak_p2` `23,195,553` B, `ref_tak_p4m` `22,867,273` B, `flac_8` `23,429,583` B on MSVC Windows vs `23,429,677` B on GCC Linux). All 24 encode and decode ratios agree within `4.28%` (`<= 5.0%` CI gate enforced by [`tools/check_docs.py`](tools/check_docs.py) and `tools/bench_competitor_timing.py --check-agreement`, which also rejects mismatched CPU models). Single-threaded encode ratios vs `FLAC 1.5.0 -8` are `9.49x–9.72x` at `-p0`, `0.14x` at `-p2`, and `0.0207x` at `-p4m`. No hosted-runner absolute wall-clock timings are reported.

<!-- COMPETITOR_TIMING_TABLE_START -->
| TAK-X Mode | Competitor | Enc Ratio (Run 1 / Run 2) | Enc Diff | Dec Ratio (Run 1 / Run 2) | Dec Diff |
| :--- | :--- | ---: | ---: | ---: | ---: |
| TAK-X `-p0` (`-tn1`) | FLAC 1.5.0 `-8` (1-thr) | `9.72x` / `9.49x` | `2.42%` | `0.85x` / `0.85x` | `0.28%` |
| TAK-X `-p0` (`-tn1`) | Reference TAK 2.3.3 `-p0` (`-tn1`) | `0.73x` / `0.71x` | `2.86%` | `0.89x` / `0.88x` | `0.82%` |
| TAK-X `-p0` (`-tn0` auto) | FLAC 1.5.0 `-8` (1-thr) | `16.12x` / `16.23x` | `0.68%` | `1.53x` / `1.54x` | `1.21%` |
| TAK-X `-p0` (`-tn0` auto) | Reference TAK 2.3.3 `-p0` (`-tn1`) | `1.21x` / `1.21x` | `0.25%` | `1.60x` / `1.61x` | `0.67%` |
| TAK-X `-p2` (`-tn1`) | FLAC 1.5.0 `-8` (1-thr) | `0.14x` / `0.14x` | `0.15%` | `0.44x` / `0.44x` | `0.28%` |
| TAK-X `-p2` (`-tn1`) | Reference TAK 2.3.3 `-p2` (`-tn1`) | `0.0134x` / `0.0128x` | `4.17%` | `0.50x` / `0.51x` | `0.37%` |
| TAK-X `-p2` (`-tn0` auto) | FLAC 1.5.0 `-8` (1-thr) | `0.37x` / `0.37x` | `0.26%` | `0.98x` / `0.98x` | `0.07%` |
| TAK-X `-p2` (`-tn0` auto) | Reference TAK 2.3.3 `-p2` (`-tn1`) | `0.0368x` / `0.0353x` | `4.28%` | `1.14x` / `1.14x` | `0.02%` |
| TAK-X `-p4m` (`-tn1`) | FLAC 1.5.0 `-8` (1-thr) | `0.0207x` / `0.0207x` | `0.03%` | `0.24x` / `0.24x` | `0.72%` |
| TAK-X `-p4m` (`-tn1`) | Reference TAK 2.3.3 `-p4m` (`-tn1`) | `0.0093x` / `0.0094x` | `1.27%` | `0.30x` / `0.29x` | `0.45%` |
| TAK-X `-p4m` (`-tn0` auto) | FLAC 1.5.0 `-8` (1-thr) | `0.0554x` / `0.0556x` | `0.27%` | `0.57x` / `0.57x` | `0.01%` |
| TAK-X `-p4m` (`-tn0` auto) | Reference TAK 2.3.3 `-p4m` (`-tn1`) | `0.0247x` / `0.0251x` | `1.57%` | `0.69x` / `0.70x` | `0.26%` |

> Measured across two Windows x64 CI runs on `AMD EPYC 9V74 80-Core Processor` (commit `0c99255`, `public_corpus_v1`, `6` tracks, `50,904,000` B PCM): rotated interleaved median of `5` encode runs (`3`× averaged for fast competitors) and `5` × `3` decode passes after `1` verified warmup pass (no hosted-runner absolute timings reported). Ratio = `competitor_median / takx_median` (`>1.00x` means TAK-X is faster; `<1.00x` means TAK-X is slower). FLAC encodes without `--verify` (1-thr default); Reference `Takc.exe` runs natively on Windows (`-tn1`); decoded PCM is verified bit-exact separately.
<!-- COMPETITOR_TIMING_TABLE_END -->

---

### Historical measurements

The two tables below are historical deterministic synthetic byte-count measurements kept for reference only (the authoritative CI-reproducible public corpus byte-count and Windows speed-ratio tables appear above). The retired `takc 2.1.0` laptop speed table was replaced by the Windows x64 CI competitor speed ratio table above; the archived `2.1.0` private-corpus compression byte counts and chart remain in [docs/assets/benchmark_studio.json](docs/assets/benchmark_studio.json) and `docs/assets/benchmark_chart_*.svg`.
- **Tables 1 & 2 (Synthetic & Extended Mastering corpora):** measured on **`2026-12-07`** with **`takc 2.2.1`** (Clang 23.1.6 Release, C++20) on an **`11th Gen Intel(R) Core(TM) i5-1135G7 @ 2.40GHz`** Windows AMD64 laptop using [tools/benchmark.py](tools/benchmark.py) (`--json`, verifying bit-exact PCM identity on every supported lossless output); backed by [docs/assets/benchmark_synthetic.json](docs/assets/benchmark_synthetic.json) and [docs/assets/benchmark_extended.json](docs/assets/benchmark_extended.json).

**Additional historical environment details (Tables 1–2):**
- **Host**: `11th Gen Intel(R) Core(TM) i5-1135G7 @ 2.40GHz` laptop (4 cores / 8 logical CPUs, AVX2/FMA, Windows AMD64)
- **Comparison tools**: Reference `Takc.exe 2.3.3` (32-bit), `FFmpeg 9.0.2` (`gyan.dev`), Python `3.12.10`
- **Carry-over note**: Tables 1 and 2 below were measured directly on `takc 2.2.1` with `tools/benchmark.py --json` (use the CI Public Reproducible Corpus tables above for current-release comparisons). In `2.3.0`, eliminating platform-dependent `libm` transcendentals, FMA contractions, and unstable sort tie-breaks made TAK-X encoding byte-identical across all 7 CI targets (`syn18` totals: `p0=500,959`, `p1=267,576`, `p2=262,629`, `p3=216,012`, `p4=225,891`, `p4m=179,624` B), while the format, decoders, and TAK 2.3.3 encoder stayed unchanged. In `2.4.0`, adding bit-identical ARM64 NEON decode kernels left encoded streams and decoded PCM unchanged. In `2.5.0`, deterministic encoder search pruning (1/8-prefix NLMS racing, cost-table single-winner rANS, pruned PARCOR polish, exact FFT autocorr, per-frame candidate caching) and bidirectional long-to-short + short-to-long NLMS cascade selection changed TAK-X `-p1+` encoded streams (format `TKX2`/`TKXC` v2.1 unchanged; `stream_hashes.json` regenerated once; `-p2` grew `+1,540` B to `22,744,180` B on the public corpus; Tables 1–2 retain the earlier `takc 2.2.1` laptop measurements). Version `2.5.1` was a maintenance, verification, CI, and documentation release with zero codec, bitstream, or `stream_hashes.json` changes. In `2.6.0`, the 20-track Public Corpus v2 was audited across all 14 new source pages, `-p2` recovered `-2,527` B on v1 and `-4,098` B on v2 with `1.0000x` counted MACs via `FastRans16` planning, `-p3` cut **counted MAC work** (excluding `FastRans16` planning; not a wall-clock speedup) **`3.033x`** below `2.4.0` with `-0.0032%` v1 / `-0.0495%` v2 size change, the preset ladder was updated so each preset is no larger than the preset below (`0/6` v1 and `0/20` v2 violations, equal sizes allowed) including the 8-bit `11.025 kHz` frame-cap fix (`73,209` B, beating Reference TAK by `-1,401` B), an interleaved median-of-5 timing ratio workflow was added, and `stream_hashes.json` was regenerated once cleanly (`94/94`, `0` overrides) with format (`TKX2`/`TKXC` v2.1) and decoders unchanged. In `2.7.0`, format (`TKX2`/`TKXC` v2.1), decoders, `stream_hashes.json` (`94/94`), and all compressed byte counts on both public corpora are **unchanged from `2.6.0`**; `2.7.0` adds dedicated encoder unit tests, `fuzz_takx_encode`, rANS planning work-counter fields (`rans_plan_ops`/`rans_plan_calls`), and bit-identical AVX2/NEON and scalar encoder-loop optimizations. In `2.8.0`, format (`TKX2`/`TKXC` v2.1), decoders, encoders, `stream_hashes.json` (`94/94`), and all compressed byte counts remain **unchanged from `2.7.0`**; `2.8.0` adds the plain C11 API (`include/takx/takx.h`, API v1.0.0), optional shared library (`-DTAKX_BUILD_SHARED=ON`), `pkg-config` (`takx.pc`), `examples/takx_to_wav.c`, `c_api_self_test`/`c_api_cli_parity`, and `fuzz_takx_c_decode`. In `2.9.0`, format (`TKX2`/`TKXC` v2.1), decoders, `takx` `-p0`, and TAK 2.3.3 compat mode stay unchanged, while exact positive-definite Toeplitz border autocorrelation (`border_r`, `kDpOrd=48`, deterministic zero-`libm` MDL/AIC `kBitsPerTap=7.0` / `kRealisticPenalty=160.0`, `max_m=96` on `n>32768`), `Float32`/`Float64` 8,192-sample base frames & widened `exp_shift` at `-p4+`, and `per_fd_keep=4` for `fd<=1` on `-p4m` recover all nine `2.6.0` Corpus v2 track regressions (`20/20` tracks `<= min(2.5.1 best, 2.8.0 -p4m)`, `-124,864` B on v2, `-30,988` B on v1, `0/6` v1, `0/20` v2 ladder inversions (`20` distinct excerpts)); `stream_hashes.json` was regenerated once (`9` changed, `30` unchanged / `39` total; `docs/assets/experiments/stream_hashes_v290_diff.txt`). In `2.10.0`, format, decoders, encoders, `stream_hashes.json` (`94/94`), and all compressed byte counts remain **unchanged from `2.9.0`**; `2.10.0` bumps the C11 API additively to `1.1.0` (`takx_rewrite_tags()`) and adds the standalone lossless tag editor (`tools/takx_tag.c`) and Python `ctypes` binding (`bindings/python/`).

#### 1. Reproducible Synthetic Corpus (`tests/generate_test_wavs.py`, 18 Files, `3,730,860` B PCM)

Anyone with `ffmpeg` on `PATH` can reproduce all TAK-X, TAK 2.3.3 compatibility, FLAC, and WavPack rows below directly from the repository (18 stereo 44.1 kHz files covering 8/16/24-bit across `sine`, `silence`, `noise`, `long`, `short`, and `impulse`). Reproducing the two Reference TAK rows and the `vs Ref TAK -p4m` column additionally requires Thomas Becker's `Takc.exe` (`--ref-takc <path>` or `TAKC_EXE`); when `Takc.exe` is absent, `tools/benchmark.py` automatically omits those rows and column.

```sh
python tests/generate_test_wavs.py
python tools/benchmark.py --dir test_matrix --glob "44100_2ch_*_*.wav" --presets full --skip-decode
```

| Codec | Corpus Size (Bytes) | Ratio (% PCM) | vs Ref TAK `-p4m` | vs FLAC `-8` (FFmpeg) |
| :--- | ---: | ---: | ---: | ---: |
| TAK-X v2.1 `-p4m` | `178,785` | `4.79%` | `-9.64 pp` | `-13.53 pp` |
| TAK-X v2.1 `-p3` | `216,020` | `5.79%` | `-8.64 pp` | `-12.53 pp` |
| TAK-X v2.1 `-p2` | `262,629` | `7.04%` | `-7.39 pp` | `-11.28 pp` |
| TAK-X v2.1 `-p1` | `267,576` | `7.17%` | `-7.26 pp` | `-11.15 pp` |
| TAKX (TAK 2.3.3 mode) `-p4m` | `444,686` | `11.92%` | `-2.51 pp` | `-6.40 pp` |
| TAKX (TAK 2.3.3 mode) `-p2` | `474,482` | `12.72%` | `-1.71 pp` | `-5.60 pp` |
| TAK-X v2.1 `-p0` | `500,959` | `13.43%` | `-1.00 pp` | `-4.89 pp` |
| Reference TAK 2.3.3 `-p4m` | `538,331` | `14.43%` | `0.00 pp` | `-3.89 pp` |
| Reference TAK 2.3.3 `-p2` | `544,910` | `14.61%` | `+0.18 pp` | `-3.71 pp` |
| FLAC `-8` (FFmpeg) | `683,417` | `18.32%` | `+3.89 pp` | `0.00 pp` |
| WavPack `-hh` (FFmpeg) | `783,472` | `21.00%` | `+6.57 pp` | `+2.68 pp` |

> **Note:** Synthetic test signals (`sine`, `silence`, `impulse`) are far more predictable than recorded music. `tests/generate_test_wavs.py` pins `anoisesrc=seed=42`, so every compressed byte count above is deterministically reproducible to the byte on `takc 2.2.1` + `FFmpeg 9.0.2` (and all lossless outputs are verified bit-exact by `tools/benchmark.py --json`, recorded directly to `docs/assets/benchmark_synthetic.json` on `2026-12-07`). Timing columns are omitted here (`--skip-decode`) because 18 short files (`0.05–5.0 s`) are dominated by per-process startup overhead; see [Encode & Decode Speed Ratios vs FLAC -8 and Reference TAK 2.3.3 (CI, Windows x64)](#encode--decode-speed-ratios-vs-flac--8-and-reference-tak-233-ci-windows-x64) above for steady-state CI speed ratios.

#### 2. Extended Mastering & High-Resolution Formats (Deterministic Synthetic Corpus)

Reproduce directly with:

```sh
python tools/benchmark.py --extended
```

| Format | TAK-X v2.1 `-p2` | TAK-X v2.1 `-p4` | WavPack `-hh` (FFmpeg) | FLAC `-8` (FFmpeg) | TAK 2.3.3 |
| :--- | ---: | ---: | ---: | ---: | :---: |
| 32-bit Integer PCM (24->32 DAW) | `51.16%` | **`50.87%`** | `52.41%` | `54.74%` | Unsupported |
| 32-bit IEEE Float (DAW stem) | `51.16%` | **`50.88%`** | `52.41%` | `53.17%` | Unsupported |
| 32-bit IEEE Float (`+3 dB` >0 dBFS) | `61.84%` | **`61.54%`** | `63.14%` | Unsupported | Unsupported |
| 64-bit IEEE Double (DAW stem) | `25.58%` | **`25.44%`** | `26.20%` | `26.59%` | Unsupported |
| 64-bit IEEE Double (`+3 dB` 53-bit) | `76.23%` | **`76.08%`** | Unsupported | Unsupported | Unsupported |
| 16-Channel 48 kHz Multitrack | `65.88%` | **`65.72%`** | `68.56%` | Unsupported (`>8 ch`) | Unsupported |
| 384 kHz 24-bit Stereo | `60.20%` | **`59.55%`** | `62.00%` | `62.09%` | Unsupported |

> **Note on Table 2:** `tools/benchmark.py --extended` attempts encoding and bit-exact lossless decode verification across TAK-X, FFmpeg WavPack, FFmpeg FLAC, and TAK 2.3.3 (`takc -e -tak`), reporting `Unsupported` only when a codec refuses the format or fails bit-exact PCM identity. Because the two `DAW stem` inputs contain exact in-range 24-bit integer multiples (`i / 2^23`), FFmpeg transparently converts them through 24-bit integer PCM (FLAC) or float32 (WavPack) and back bit-identically; out-of-range `+3 dB` float peaks (FLAC) and full 53-bit IEEE doubles (WavPack and FLAC) cannot round-trip bit-identically and report `Unsupported`.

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
| **Native Lossy Codecs** | `.qoa` (Quite OK Audio), `.ulaw`, `.alaw` (`--raw` required), WAV/AIFC/AU `G.711`, `IMA-ADPCM` read/write & `MS-ADPCM` read (WAV only) | Built-in C++20 | Bidirectional R / W | Bidirectional R / W |
| **Perceptual Lossy Codecs** | `.mp3`, `.opus`, `.ogg`, `.aac`, `.m4a -oc=aac`, `.ac3`, `.eac3`, `.mp2`, `.wma` | FFmpeg bridge | Bidirectional R / W | Bidirectional R / W |

> **Conversion scope & limits:** `takc` converts **only to and from `.tak` / `.takx`** (encoding to a non-TAK output extension such as `takc in.flac out.wav` is rejected unless `-tak`/`-x` is explicit; for foreign-to-foreign conversion, encode to `.tak`/`.takx` first and decode with `-d`). Built-in Tier-1 codecs (`--backend=native`) have zero external dependencies, while native foreign containers are buffered fully in memory during transcode. TAK 2.3.3 encoder mode supports **1–6 channels**, **6,000–192,000 Hz**, and **8/16/24-bit** integer PCM (or float32 quantized to 24-bit with `-lossy`). Tier-2 codecs invoke `ffmpeg`/`ffprobe` directly via OS process APIs (`CreateProcessW` with `PATH`-only `SearchPathW` resolution on Windows, `execvp` on POSIX; never a shell) when `ffmpeg` is present on `PATH`.

---

## Building

Requires CMake `>= 3.16` and a C++20 compiler (`g++`, `clang++`, or MSVC).

### CI-Verified Platforms & Compilers

All 7 targets below are built with `-Wall -Wextra -Wpedantic -Werror` (or `/W4 /WX` on MSVC) and verified via CTest in [.github/workflows/ci.yml](.github/workflows/ci.yml) (see [`docs/VERIFICATION.md`](docs/VERIFICATION.md)):

| Platform | Architecture | Compiler | CI Workflow Role |
| :--- | :--- | :--- | :--- |
| Linux (`ubuntu-24.04`) | x86-64 | GCC, Clang | Build + CTest + ASan/UBSan + Coverage + Code Quality + Wine `Takc.exe` compat + libFuzzer |
| Linux (`ubuntu-24.04-arm`) | ARM64 | GCC | Build + CTest + scalar parity + ARM64 decode benchmark |
| Linux (`ubuntu-24.04`) | x86 (32-bit, `-m32`) | GCC (`g++-multilib`) | Build + CTest |
| macOS (`macos-15`) | ARM64 | Apple Clang | Build + CTest + scalar parity + Consumer jobs |
| Windows (`windows-2022`) | x64 & x86 (`Win32`) | MSVC | Build + CTest + Consumer jobs |

Releases since 2.14.0 also have an archive for Intel Macs (`takx-macos-intel.tar.gz`, macOS 14 or later). The release workflow builds it on an Intel Mac and runs the full test suite and the checks of the unpacked archive there; only the export through FFmpeg is not checked on Intel. Pull requests are tested on Apple Silicon only, and the Python wheels are for Apple Silicon.

### CMake (Recommended)

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
```

The CLI binary is produced at `build/bin/takc` (or `build/bin/Release/takc.exe` on multi-config Visual Studio generators), and the C++20 library consumer example at `build/bin/takx_library_example` (or `build/bin/Release/takx_library_example.exe` on multi-config Visual Studio generators).

### Single-Command Compile (No CMake Required)

```sh
clang++ -std=c++20 -O2 -ffp-contract=off -pthread -Iinclude \
    src/takx/*.cpp src/io/*.cpp src/tak_compat/*.cpp src/cli/*.cpp \
    -o takc
```

(`g++ -std=c++20 -O2 -ffp-contract=off -pthread ...` works identically on Linux.)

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
takc -d -V=2 output.tak portable.mp3   # MP3 and M4A keep the tags and cover pictures

# Direct .tak <-> .takx cross-codec transcoding (preserves tags & WAV archival metadata)
takc -p4m legacy.tak upgraded.takx
takc -p2 upgraded.takx compat.tak

# FLAC <-> TAK-X preserves embedded cover art, cue sheets & multi-valued UTF-8 tags
takc -e -x -p2 album_track.flac album_track.takx
takc -d album_track.takx restored.flac

# Recursively convert a music library folder (decode-verifies each file, skips unchanged via .takc_state.tsv)
takc -e -x -p2 /path/to/music /path/to/takx_library

# And back, with tags, pictures, and cue sheets (add --dry-run to either direction to see what it would do)
takc -d -f=flac /path/to/takx_library /path/to/flac

# Recursively verify all .takx / .tak files in a folder (CRC + stored MD5)
takc --verify /path/to/takx_library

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

### Choosing a Preset

Every preset is lossless. They differ in the size of the files and in the time it takes to write and to read them. The higher the preset, the smaller the file, on every track of both public corpora. The table is for `.takx` files (`-e -x`).

<!-- PRESET_GUIDE_TABLE_START -->
| Preset | For | Size against FLAC `-8` | Encodes, Windows / Linux | Decodes, Windows / Linux |
| :--- | :--- | ---: | ---: | ---: |
| `-p0` | Recording, drafts, and slow machines: the fastest to write and to read | `-1.2%` | `4.66x` / `1.77x` | `0.79x` / `0.83x` |
| `-p1` | Large libraries in little time | `-3.5%` | `0.42x` / `0.14x` | `0.55x` / `0.56x` |
| `-p2` | The default, for everyday use | `-4.6%` | `0.12x` / `0.04x` | `0.39x` / `0.42x` |
| `-p3` | Smaller than the default, and still quick to read | `-5.3%` | `0.06x` / `0.02x` | `0.27x` / `0.26x` |
| `-p4` | Archives; `-p4m` saves a little more | `-5.4%` | `0.03x` / `0.01x` | `0.23x` / `0.24x` |
| `-p4m` | Archives, where each byte counts and time does not | `-5.7%` | `0.02x` / `0.01x` | `0.24x` / `0.23x` |

Speeds are for one thread, as a multiple of that of FLAC `-8`: `2.00x` needs half its time. Size and speed are from run [`53251771296`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/53251771296) on `4c98e48`, with the 19 integer tracks of Public Corpus v2, `flac 1.5.0`, Windows on AMD EPYC 7763 64-Core Processor, and Linux on AMD EPYC 9V74 80-Core Processor. Both programs were built from their sources, with MSVC on Windows and with GCC on Linux. Other processors and compilers give other ratios.
<!-- PRESET_GUIDE_TABLE_END -->

### Converting a Folder

```bash
takc -e -x -p2 /path/to/music /path/to/library   # convert, then run again whenever the music changes
takc --verify /path/to/library                   # check every .takx/.tak file
takc --verify --source /path/to/music /path/to/library   # check the originals against the record
takc --verify --source /path/to/music --restore /path/to/library   # and put damaged ones back from their copies
takc --verify --source /path/to/music --record /path/to/library   # record the originals of an older library
takc -d -f=flac /path/to/library /path/to/flac   # and back to .flac, or to .wav with -f=wav
takc -d -f=flac --dry-run /path/to/library /path/to/flac   # only say what that would do
takc -e -x -p2 --copy-others /path/to/music /path/to/library   # and copy .mp3 files, covers, and playlists as they are
```

- Every output is checked before it gets its final name: a `.takx`, `.tak`, or `.flac` file is decoded and compared, and for a `.wav` file the checksums stored in the source must match. A file that fails is named on `stderr`, the others continue, and the exit code is `1`.
- **Damage that `takc` can notice never replaces a good copy.** A `.flac` file that fails its checksums, or that is damaged at its start, is an error for a single file and in a folder. FFmpeg gets a `.flac` file only when its first bytes are those of another format, and `--backend=ffmpeg` still decodes a damaged one when you want what is left of it. When FFmpeg reports an error in a `.wv`, `.tta`, `.ape`, or ALAC file, that is an error too. A `.flac` whose only fault is a wrong number of samples in its header is converted with a warning when its MD5 matches, and is an error when it has no MD5. In a folder conversion, before replacing an existing output (for example when converting again with another preset), `takc` also compares the source's MD5 with the recorded one: if the file's size, modification time, and correction file are unchanged while its MD5 is not, `takc` keeps the existing output, names the file on `stderr`, continues the rest, and exits `1` (`-overwrite` replaces it). What `takc` cannot notice: a `.wav`, `.aiff`, `.caf`, or `.au` with a new date and damage in more than one spot looks like an edited one; ALAC and the lossy formats have no checksums, so most of their damage goes unseen; and files that `2.14.0` or older converted have no MD5 on record.
- **Run again**, `takc` converts only files whose size, modification time, or correction file changed, or all of them when other options are given. It keeps this record in the output folder, in `.takc_state.tsv`. Both folders may be moved or renamed. When a `.wav`, `.aiff`, `.caf`, or `.au` file has a new date but its old size, `takc` first compares its audio with that of the output. If only one spot of less than 64 KiB differs, that may be damage: the output stays, and the file is an error that names the spot. If you did edit it, delete the output and run again, or use `-overwrite`.
- **New tags reach the library without a new conversion.** When you edit the tags or covers of a `.flac`, `.takx`, or `.tak` file, the next run decodes it once to prove that its audio is still that of the copy, and writes only the copy's tags anew. The audio of the copy stays as it is, byte for byte, and the same holds for `-d -f=flac`. The summary counts these files as `retagged`, and `--dry-run` says `Would retag:`. This needs a file whose header names the MD5, the sample rate, the channels, and the bit depth of its audio, as every usual `.flac` does; other files, and a `.flac` with 12 or 20 bits per sample, are converted again. When the audio is not the same, the rules for a damaged original apply.
- **Existing files that `takc` did not record** (copied there, or converted one by one) are not replaced without `-overwrite`. On a terminal `takc` asks; in a script it reports them as failed. The same holds for a `.flac` or `.wav` file that you changed after `takc` wrote it, and for a file from which the source itself was made. When the size of such a file is the same but its time is not, `takc` compares all of it, so a copied file is not taken for a changed one; a `.flac` or `.wav` output edit that keeps both size and time is not detected during conversion.
- **`-d` keeps** the audio of every `.takx` and `.tak` file, using the correction file beside it if there is one. `-f=flac` also keeps tags, pictures, and cue sheets. `.wav`, the default as for a single file, holds none of these, and a warning says how many files have them; a file that was made from a `.wav` file becomes the same file again. FLAC has no floating-point samples: such files are refused unless you choose `-f=wav` or `--pcm-bits=24`.
- **A `.tak` file that ends within its tag block** still has all of its audio, but its tags and pictures are lost. It is converted, and it passes `--verify` and `-t`, each time with one warning that names it.
- **`-d -f=flac` converts several files at the same time,** as many as `-tn` allows; with `-tn1` it converts one after another. The files, their order in the messages, and the record are the same. With long files this can take about 1 GiB of memory. In the other directions one file already uses all threads.
- **On a terminal, one line shows how far the run is and how long it will still take:** `[encode 3/10  37% 12s, 0:20 left] Album/song.wav`. The percentage and the time left follow from the size of the files that have to be converted; files that are skipped do not count, and a long file moves the line while it is converted. The time appears after one second of work. `--verify` shows the same. Nothing of this is written to a file or a pipe, or with `-q`.
- **`--dry-run`** lists what would be converted and what would fail, and writes nothing. It reads only the start of each file, so damage further on shows only in the real run. Where `takc` would ask before it replaces a file, it counts the file as failed.
- **What is not converted is counted.** The last lines say how many files were left out, and how many lossy ones (`.mp3`, `.aac`, `.ogg`, `.opus`) were decoded and stored lossless, which makes them larger and not better. **`--copy-others`** copies both kinds instead: lossy music, pictures (`.jpg`, `.png`, `.gif`, `.bmp`, `.webp`), `.cue`, `.log`, `.m3u`, and `.m3u8` files reach the library unchanged and with their names. Copies are recorded and follow the same rules as converted files: a second run copies only what changed, a copy that you edited stays unless you use `-overwrite`, and `--prune`, `--verify`, and `--verify --source` know them. Playlists and cue sheets still name the old files. An `.m4a` may hold lossless ALAC, so it is always converted.
- Two sources that would get the same output name, such as `song.wav` and `song.flac` in one folder, are both refused.
- The embedded pictures of one FLAC file may take up 12 MiB together. Pictures that do not fit are left out, with one warning that names the file.
- Hybrid mode (`-lossy -c`), a correction file path (`-c=<path>`), `--seek`, and `--recover` work on single files only.

### Tags and Cover Pictures

`takc` keeps every value of every tag with its line breaks, and every picture with its type and description, as far as the source has them. In a `.takx` file, and in a `.flac` file made from it, the fields have the names that FLAC files use (`ALBUMARTIST`, `TRACKNUMBER`, `TRACKTOTAL`, `DATE`, `LYRICS`, ...); a field that `takc` does not know keeps its own name.

| Source | What is read | Read by |
| :--- | :--- | :--- |
| `.flac` | Tags, pictures, cue sheet | `takc` |
| `.wav`, `.rf64`, `.aiff` | ID3 chunk (2.2 to 2.4), `LIST INFO`, the text chunks of AIFF | `takc` |
| `.caf` | Information chunk | `takc` |
| `.mp3`, `.aac`, `.tta`, `.dsf` | ID3 (2.2 to 2.4, at the start or the end) and APE tags; ID3v1 when there is nothing else | `takc`; ID3v1 by FFmpeg |
| `.wv`, `.ape`, `.mpc` | APE tags with their pictures | `takc` |
| `.ogg`, `.opus`, `.spx` | Vorbis comments with their pictures | `takc` |
| `.m4a`, `.alac` | iTunes tags with free fields and pictures | `takc` |
| `.wma`, `.asf` | The fields of Windows Media and its pictures | `takc` |
| `.mka`, `.mkv`, `.webm` | Tags of the track, the album, and the set, and the attached pictures | `takc` |
| Others | Tags and pictures. Of several values of one field, FFmpeg may pass on only one | FFmpeg |

- When a file has several kinds of tags, the first one in this order wins for each field: ID3, APE, `LIST INFO` and text chunks, ID3v1.
- When a `.wma` or `.mka` file has several tracks, the tags of the file and those of its first audio track count.
- **What cannot be kept is named,** in one warning for each file: private and binary fields (`PRIV`, `GEOB`), compressed fields, the tags of single chapters in a `.mka`, and pictures beyond the 12 MiB that the pictures of one file may take up together. The name of the program that made the source is left out without a warning.
- A `.wav` file keeps its own chunks too, and comes back byte for byte. When a `.wav` arrives through a pipe, its tags are only there.
- `.mp3` and `.m4a` files made with `-d` get these fields under the names that players look for. `--no-tags` leaves all tags out.

### When Sources Are Moved, Renamed, or Deleted

```bash
takc -e -x -p2 --prune --dry-run /path/to/music /path/to/library   # list what would be moved and deleted
takc -e -x -p2 --prune /path/to/music /path/to/library             # the library follows the music
```

When a source is gone, its output stays. Each run of `-e` or `-d` on a folder names such outputs (`Source is gone: Album/song.takx`) and counts them. Nothing else happens to them without `--prune`.

With `--prune` the output of a moved or renamed source is moved too, instead of converting the source again, and the output of a deleted source is deleted. Folders that this leaves empty are removed.

**Do not use `--prune` if you delete your originals after converting them.** The outputs are then the only copies, and `--prune` deletes them.

What the words mean:

- **Written by `takc`:** the output is recorded in `.takc_state.tsv`, by version 2.15.0 or later, as made from this input folder. Everything else in the output folder is never touched.
- **Gone:** the whole input folder could be read, and nothing in it has the recorded name of the source, neither in its listing nor right before the output is deleted. A file that exists but cannot be opened is not gone.
- **Unchanged:** the output is a file with the recorded size and the recorded MD5 of all its bytes. `takc` reads it right before it moves or deletes it.
- **Moved:** the source is gone, and a source without an output has the same file extension and the same content (size and MD5 of all bytes, those of a correction file included). The options must be the same as well, or the file is converted again.

`--prune` leaves an output where it is, and names the reason, when:

- it was changed, or is read-only;
- its source may only have a new name: one with the same content, or with the same size and an unreadable content, could not be converted in this run;
- it was recorded by an older version. Delete such an output yourself. `--verify --source <music> --record <library>` records the others without converting them;
- it is a link, or a link leads to it from the output folder;
- it is also a file of the input folder, or the output of a source that exists;
- its source is not found elsewhere, and the folder of the source still exists but is empty: a drive may be missing there. If you emptied it yourself, delete it.

`--prune` deletes nothing, and the exit code is `1`, when:

- the input folder has no audio file, cannot be read completely, or disappears during the run;
- more than half of the recorded sources are gone, because another drive may have the same path now. `--prune=all` deletes their outputs all the same;
- the record is damaged;
- the input folder is also the output folder. Then nothing is converted either.

Without `--prune` a moved source is converted again and its old output stays, because a player or a playlist may still use the old name. If `takc` is interrupted at any point, run it again: it recognises its own files and goes on.

### Checking Originals Against the Record (`--verify --source`)

```bash
takc --verify --source /path/to/music /path/to/library
```

`takc --verify --source <music> <library>` reads every recorded source in `<music>` again and compares its MD5 with `<library>/.takc_state.tsv`. It writes and repairs nothing without [`--restore`](#putting-damaged-originals-back---restore), and works in both directions (`<music> -> <library>` and `<library> -> <flac_or_wav>`). It checks as many files at once as `-tn` allows, at most eight, and reads from one of them at a time, so that a hard disk is not slowed down.

How each source is classified:

- **Unchanged:** its MD5 matches the record, whatever its modification time says.
- **Changed, its audio is intact (`.flac`, `.tak`, `.takx`):** its MD5 differs, and the format's own whole-file checks pass (frame CRCs and MD5 for `.flac`, `.tak`, and `.takx`). This is what a tag editor leaves, even one that preserves the modification time. Note that `.flac` and `.tak` tags are not covered by their format CRCs, whereas `.takx` `TagMeta` chunks are CRC-32 protected (so a raw byte flip in `.takx` tags fails the check). A `.flac` with both an all-zero `STREAMINFO` MD5 and an unknown (`0`) total sample count cut cleanly between frames also passes its frame CRCs.
- **Damaged:** a `.flac`, `.tak`, or `.takx` source whose own whole-file checks fail (even with a new modification time); a source of any other format (`.wav`, `.aiff`, `.caf`, `.au`, and the rest) whose MD5 changed while its size and modification time stayed the same (an edit that preserves both size and time looks identical to silent rot); a `.wav`, `.aiff`, `.caf`, or `.au` source with a new date and its old size whose audio differs from that of its copy in only one spot of less than 64 KiB, or whose header is damaged (the line says how many samples differ and where, and that it may be an edit; a library made with `-ihs` needs `-ihs` here, too); or a source that can be opened but not read to its end.
- **Not checked:** a source that cannot be opened, because another program has it open or its permissions forbid it. That says nothing about its content, so there is no command for it; check it again later.
- **Changed since the conversion:** a source without its own format checks whose MD5 changed along with a new date or size (`convert it again`). For a `.wav`, `.aiff`, `.caf`, or `.au` source of the same size, the line also says how many samples differ and where, or that the audio is still the same.
- **Moved, gone, new:** a missing recorded source and an unrecorded audio file are matched by size, extension, correction-file presence, and MD5 (as `--prune` does). Unmatched ones are reported as gone or counted as new.
- **Not recorded:** files converted by 2.14.0 or older have no source MD5 in `.takc_state.tsv`. They are only counted, and `takc` prints the command that records them (see below).

Output and restoration:

- `takc` prints one line each for `Changed:`, `Damaged:`, `Moved:`, and `Gone:` files, and counts `unchanged`, `new`, and `not recorded` in the final `Sources:` summary.
- For every damaged source, `takc` verifies that the copy in `<library>` still has its recorded MD5, is not a lossy `.takx`, was not made with `-noc` from a source with a correction file, and matches the source's sample rate, channel count, and bit depth before saying that the copy still holds the audio. When the damage is in the header of a `.wav`, it decodes the copy and compares the whole file with the recorded MD5; for other formats it gives the copy's format and says that the original's cannot be read. When the date or size of the source is not the recorded one, somebody may have edited it before it was damaged: the line then says that the copy holds the audio as it was at the last conversion. For `.tak` copies made with `-lossy`, the `.tak` container carries no lossy flag, so `takc` cannot tell them apart from lossless `.tak` copies. In a short sound between silence, their loss can look like damage in one spot; the message then asks whether the copy was made with `-lossy`.
- When the copy holds the audio, `takc` prints a ready-to-run `Restore:` command. It replaces the original only when its date and size are as recorded and its format is the copy's; otherwise it writes `<name>.restored.<ext>` beside it. There is a command for formats that `takc` writes natively (`.wav`, `.flac`, `.aiff`, `.caf`, `.au`, `.w64`, `.rf64`, `.tak`, `.takx`), quoted for `cmd.exe` on Windows (note: PowerShell parses `$` inside double quotes differently from `cmd.exe`) and for POSIX `sh` elsewhere. For other source formats (`.mp3`, `.wv`, `.m4a`, `.ape`, `.qoa`, etc.) or for a `.tak`/`.takx` source with a correction file (where overwriting in place beside an old `.takc`/`.takxc` would break decoding), it tells you to decode to a new `.flac` file (or keep the `.flac`/`.wav` copy) without overwriting in place. From a `.wav` copy, tags are not restored.
- If no line in `.takc_state.tsv` matches the path of `<music>` because the folder was moved, `takc` checks the recorded lines whose source exists in `<music>` and says so. Without a usable record or any matching source, it exits `1`.
- Exit code is `1` if any source is damaged (and was not restored) or could not be checked, or with `--record` differs from its copy, if a damaged source's copy is missing or mismatched, if the record is unusable, or on Ctrl+C; otherwise `0`. `--source <dir>` and `--source=<dir>` are accepted only with `--verify` and a folder, and cannot be combined with `-t`, `-c`, or `-noc`.

#### Putting damaged originals back (`--restore`)

```bash
takc --verify --source /path/to/music --restore --dry-run /path/to/library   # say which, and write nothing
takc --verify --source /path/to/music --restore /path/to/library
```

`--restore` makes a damaged original again from its copy, and replaces it only when the result is proven to be the original:

- **`.wav`, `.aiff`, `.caf`, `.au`, `.w64`, `.rf64`:** the new file has the recorded MD5, so it is the same byte for byte. That holds for files that `takc` or a program with the same layout wrote. A `.wav` with other chunks, or an `.aiff` from another program, is another file with the same audio; it is not replaced.
- **`.flac`, `.tak`, `.takx`:** the audio has the MD5 that the damaged original holds in its header, and the same sample rate, channel count, and bit depth. Tags and pictures come from the copy. A `.wav` copy holds none; then they come from the damaged original when they can still be read, and otherwise `takc` says that there are none. The file is compressed anew, so its size may be another one.

What `takc` does with the files:

- The damaged original stays, as `<name>.damaged` beside the new one (`<name>.damaged2`, and so on, when that name is taken). `takc` never deletes it. Delete it when you have listened to the restored file.
- The restored file gets the current date, so that backup programs notice it. `.takc_state.tsv` is updated: `--verify --source` then calls it unchanged, and the next conversion skips it.
- When `takc` is ended at any point, no file is lost. Run it again and it goes on.

An original is not touched, and the reason is in its `Damaged:` line, when its date or size is not the recorded one (somebody may have edited it), when the copy is missing, changed, or lossy, when it is read-only or a link, when it has a correction file or is a lossy `.takx` itself, or when the proof fails. If the copy still holds the audio, a `Restore:` command that writes to a new name follows. The exit code is `0` when every original is intact or was restored.

#### Libraries converted by 2.14.0 or older (`--record`)

```bash
takc --verify --source /path/to/music --record /path/to/library
```

`--record` compares each original without an MD5 in the record with its copy, and converts nothing. It decodes both with the checks of their formats and compares sample rate, channel count, bit depth, and all samples. When they are the same, it adds the MD5s of both files to `.takc_state.tsv`; from then on `--verify --source` and `--prune` work with the file as if a newer version had converted it. It writes to no other file. You can stop it at any time: what is recorded stays recorded, and the next run goes on with the rest.

What it does not record:

- **Damaged:** the original fails the checks of its format. `takc` prints the `Restore:` command as above if the copy passes its own.
- **Differs:** the audio is not the same, or the copy is damaged. When both files pass their checks, `takc` cannot say which one is right. A copy made with `--pcm-bits` or a `.tak` made with `-lossy` always differs, and an `.mp3` or another lossy original may differ when FFmpeg is not the version that decoded it then.
- **Lossy copies (`.takx` made with `-lossy`)** are only counted.
- **Not recorded, with the reason:** the original has a new date, size, or correction file (convert it again), the copy is missing or has another size, FFmpeg is needed but not installed, or the original is a file without a header.

### CLI Options Reference

**Exit codes & output safety:** `takc` exits `0` on success, `1` on any error (including invalid arguments, integrity failure, or a declined / non-interactive overwrite prompt), and `2` on partial recovery (`--recover`, when one or more damaged frames are replaced with silence). Every single-file output path writes to a unique sibling temporary file and renames atomically on success (leaving no partial output file and preserving pre-existing destinations on failure); hybrid pairs (`.tak`/`.takc` and `.takx`/`.takxc`) are renamed sequentially (main file, then correction sidecar).

| Flag | Description |
| :--- | :--- |
| `-e` / `-d` / `-t` | Force encode, decode, or integrity test (no audio written). `-e <in_dir> [out_dir]` and `-d [-f=flac] <in_dir> [out_dir]` convert a whole folder (see [above](#converting-a-folder)). For `.tak`, `-t` verifies frame and metadata CRC-24s and `-md5` adds PCM MD5 verification; for `.takx`, `-t` and `-d` always verify CRC-32s and stored PCM MD5 (when present and not seeking). |
| `--verify` | Verify a file or recursively verify a folder of `.tak`/`.takx` files (CRC-32/CRC-24 + stored MD5). Names damaged files on `stderr`, prints a summary, and exits `1` when a file is damaged or the folder has none. Always checks whole files, so it cannot be combined with `--seek`. |
| `--source <dir>`, `--source=<dir>` | With `--verify` and a converted folder (`takc --verify --source <music> <library>`): check every recorded original in `<music>` against `<library>/.takc_state.tsv` in either direction, classify changed/damaged/moved/gone originals, and print restore commands when the copy still holds the audio (cannot be combined with `-t`, `-c`, or `-noc`). |
| `--record` | With `--verify --source <music>` and a converted folder: compare the originals that 2.14.0 or older converted with their copies, and record those with the same audio. Converts nothing (see [above](#libraries-converted-by-2140-or-older---record)) |
| `--restore` | With `--verify --source <music>` and a converted folder: replace each damaged original with one made from its copy, if that is proven to be the same, and keep the damaged file as `<name>.damaged` (see [above](#putting-damaged-originals-back---restore)) |
| `--dry-run` | With `-e` or `-d` and a folder: list what would be converted and what would fail, and write nothing. With `--restore`: the same for damaged originals. |
| `--prune` | With `-e` or `-d` and a folder: move the outputs of moved sources and delete the outputs of deleted ones, if `takc` wrote them and they are unchanged (see [above](#when-sources-are-moved-renamed-or-deleted)). With `--dry-run`, only list them. `--prune=all` does it even when more than half of the sources are gone. |
| `--copy-others` | With `-e` or `-d` and a folder: copy lossy music, pictures, `.cue`, `.log`, and `.m3u` files unchanged into the output folder (see [above](#converting-a-folder)). |
| `-x`, `-takx`, `--takx`, `--format=takx` | Use **TAK-X v2.1** format (`.takx` / `.takxc`) |
| `-tak`, `--tak`, `--compat`, `--format=tak` | Force **TAK 2.3.3** compatible format (`.tak` / `.takc`) |
| `--formats`, `-formats` | List all supported lossless and lossy audio formats and backends |
| `-f=<FMT>`, `--format=<FMT>`, `--out-format=<FMT>` | Explicit output format (also auto-sets extension when output filename is omitted) |
| `--in-format=<FMT>` | Explicit input format hint (for `stdin` `-` or extensionless inputs) |
| `-oc=<CODEC>`, `--out-codec=<C>` | Explicit output sub-codec (e.g. `alac`/`aac` for `.m4a`; `pcm`/`ulaw`/`alaw`/`adpcm` for `.wav`) |
| `-b=<RATE>`, `--bitrate=<RATE>` | Target bitrate for lossy formats (e.g. `128k`, `192k`, `256k`, `320k`) |
| `-V=<Q>`, `--vbr=<Q>` | Target VBR quality (`0..9` for MP3 LAME, `0..10` for Ogg Vorbis) |
| `--raw=<SR>:<CH>:<FMT>` | Headerless raw audio spec (required for `.raw`/`.ulaw`/`.alaw` input, e.g. `44100:2:s16le`, `48000:2:f32be`, `8000:1:ulaw`) |
| `--pcm-bits=<8\|16\|24\|32>` | Convert integer PCM bit depth during encode, decode, or `.takx` -> `.tak` transcoding |
| `--backend=<auto\|native\|ffmpeg>` | Select transcoding backend (`auto` prefers built-in C++20 codecs first) |
| `-p0`..`-p4` (`e`/`m`), `-pMax`, `-p5` | Compression preset (`-p0` fastest, `-p2` default, `-p4m`/`-pMax` maximum compression) |
| `-lossy[#]` | Optional psychoacoustic lossy mode (`0` Compact .. `5` Audiophile, default `3`; off = lossless) |
| `-c[=path]` / `-noc`, `--no-correction` | Hybrid correction sidecar (`.takc` / `.takxc`) emit/require, or ignore for standalone lossy |
| `-st[=N]`, `--seek-table[=N]` | Write TAK 2.3.3 `TKST` seek table (`N` = frame interval `1..65535`, default `4`; no-op in TAK-X mode, which always writes a 64-bit SeekTable) |
| `--seek=S[:E]` | Sample-accurate range decode (`samples` or seconds with `s` suffix, e.g. `1.5s:5.0s`) |
| `--recover` | Recover damaged `.takx` files on `-d`/`-t`: skip CRC-failed or corrupt frames via `SeekTable` resync, write silence for lost samples, report lost ranges, and exit `2` (or `0` if undamaged) |
| `--no-pitch`, `--no-sparse`, `--no-nlms`, `--no-adaptive-frames` | Disable individual TAK-X predictor/framing stages (TAK-X only) |
| `-ex`, `--exhaustive-entropy` / `--max-entropy-mode=M` | Exhaustive TAK 2.3.3 entropy DP / entropy mode cap `1..50` (TAK 2.3.3 only; no-op in TAK-X mode) |
| `-dcl=W`, `--decode-cost=W` / `--max-decode-taps=N` | Explicit decoder-complexity RD weight (`J = B + W * C_d`) / hard predictor order ceiling (`0` = preset default, or `4..256`) |
| `--strict-archival` | Require guaranteed whole-file byte-identical WAV/RF64 recovery. For `.wav` files with more than 1 MiB of other chunks, use `-x`: a `.tak` file cannot hold them and is refused |
| `-fsl#` | TAK 2.3.3 frame size limit (`512`, `1024`, `2048`, `4096`, `8192`, `16384`; no-op in TAK-X mode) |
| `-wm#` | Wave metadata archival (`0` = disable, `1` = default 1 MiB, `46..1048576` = TAK 2.3.3 byte cap; numeric byte limits are no-ops in TAK-X mode). `takc` warns when a `.tak` file leaves out chunks that exceed the limit |
| `-tt k=v` / `--no-tags` | Add UTF-8 metadata tag / suppress automatic cross-format tag propagation |
| `-tn#` | Thread count (`0`/`Auto`/`Max` = automatic, `1..64`; parallelizes encode & both TAK 2.3.3 and TAK-X decode) |
| `-md5`, `-v`, `-ihs`, `-fi[#]`/`-fim#`, `-overwrite`/`--overwrite`, `-q`/`-silent`/`--quiet`, `-w`, `-h`/`--help`, `-version`/`--version` | MD5 store/verify, post-encode verify, streaming header ignore, file info (`-fi0..5` accepted for `Takc.exe` compat), overwrite, quiet, wait-on-exit, help, version |

---

## Using as a C++20 or C11 Library

Consume the libraries either from an installed prefix via `find_package(takx CONFIG REQUIRED)` or directly from source via `FetchContent` / `add_subdirectory` (tests, examples, CLI, and install rules default to `OFF` automatically when consumed as a subproject, and can be overridden with `TAKX_BUILD_*` / `TAKX_INSTALL`). Both flows expose identical `takx::` targets and are compiled and executed in CI across Linux, macOS, and Windows ([examples/find_package_consumer](examples/find_package_consumer/CMakeLists.txt), [examples/fetchcontent_consumer](examples/fetchcontent_consumer/CMakeLists.txt), and [examples/library_example.cpp](examples/library_example.cpp)):

```cmake
# Installed package (after `cmake --install build --prefix /path/to/prefix`):
find_package(takx CONFIG REQUIRED)
target_link_libraries(your_app PRIVATE takx::takx_core takx::tak_io)

# Or via FetchContent / add_subdirectory (same takx:: target names):
# FetchContent_Declare(takx_audio_codec GIT_REPOSITORY https://github.com/mkduncan/TAKX-Audio-Codec.git GIT_TAG v2.10.0)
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

> **Licensing note for library consumers:** `takx::takx_core`, `takx::tak_io`, and the optional shared C11 library `takx::takx` (`-DTAKX_BUILD_SHARED=ON`) are standalone **MIT-licensed** libraries with zero LGPL dependencies. Linking the optional TAK 2.3.3 compatibility libraries (`takx::takdec_core`, `takx::takenc_core`) or distributing the `takc` CLI binary is governed by **GNU LGPL-2.1-or-later**. See [License & Relationship to TAK](#license--relationship-to-tak).

### C11 Interface (`include/takx/takx.h`, API v1.3.0)

For player plug-ins, C applications, and FFI bindings in other languages, [`include/takx/takx.h`](include/takx/takx.h) exposes a plain C11 interface (implemented in [`src/takx/takx_c.cpp`](src/takx/takx_c.cpp)) with its own semantic version (`TAKX_C_API_VERSION` `1.3.0`, independent of the codec release version). No C++ types or exceptions cross the ABI boundary; every fallible function returns a `takx_status` code (`takx_status_string()` for diagnostics).

- **Capabilities:** callback-based streaming decode (`takx_read_fn` + optional `takx_seek_fn`), stream format/length/MD5 inspection (`takx_decoder_get_info()`), UTF-8 tag listing/lookup (`takx_decoder_get_tag_count()`, `takx_decoder_get_tag()`, `takx_decoder_find_tag()`), interleaved PCM frame decoding (`takx_decoder_read_frames()`), sample-accurate seeking (`takx_decoder_seek()`), callback-based lossless encoding (`takx_encoder_create()`, `takx_encoder_add_tag()`, `takx_encoder_write_frames()`, `takx_encoder_finish()`, optional `wave_head`/`wave_tail`), and streaming lossless tag rewriting without re-encoding audio (`takx_rewrite_tags()`, added in API `1.1.0`). `takx_decoder_get_trailing_bytes()` (API `1.2.0`) tells how many bytes follow the end of the stream; decoding ignores them, and `takx_rewrite_tags()` refuses such a file, because its output would lack them. A tag with several values (two artists, two pictures) has a NUL between each two; `takx_decoder_get_tag_sized()`, `takx_encoder_add_tag_sized()`, and `takx_rewrite_tags_sized()` (API `1.3.0`) take and give lengths and keep them all, while the functions with NUL-terminated strings end at the first.
- **Tag editor & Python binding:** [`tools/takx_tag.c`](tools/takx_tag.c) (`takx_tag`, MIT, installed under `bin/` in release archives) reads and rewrites `.takx` tags using `takx.h` alone without touching `kChunkAudioFrame` bytes (`takx_tag_suite`, `16` checks). `--set KEY=VALUE` replaces all values of a tag, `--add KEY=VALUE` gives it one more, `--remove KEY` deletes it; every other tag stays byte for byte as it was. [`bindings/python/`](bindings/python/) provides a zero-dependency `ctypes` wrapper (`Decoder`, `Encoder`, `decode_file`, `rewrite_tags`, `StreamInfo`, `SampleFormat`) over `libtakx` / `takx.dll`, bundled in `v2.10.0`+ release archives and verified in CI on Linux x64, Windows x64, and macOS ARM64 (`python_bindings_suite`, `41` checks across all `35` conformance vectors plus seek/encode/`rewrite_tags`). `takx.load_library()` prefers the wheel-bundled `takx/_lib/` shared library before system paths unless `TAKX_LIBRARY` or `library_path=` is set.
- **Targets & `pkg-config`:** Compiled directly into the MIT `takx::takx_core` static target. Pass `-DTAKX_BUILD_SHARED=ON` to also build the MIT shared library (`takx::takx` / `libtakx.so` / `libtakx.dylib` / `takx.dll`, symbol-hidden except `TAKX_API`). Installing the MIT component writes a relocatable `takx.pc` (`prefix=${pcfiledir}/../..`) under `${CMAKE_INSTALL_LIBDIR}/pkgconfig/`. Every `v2.8.0`+ release archive bundles the MIT SDK (`include/takx/takx.h`, `lib/libtakx*` or `bin/takx.dll` + `lib/takx.lib`, `lib/pkgconfig/takx.pc`, and `examples/takx_to_wav.c`) alongside `takc`, smoke-tested from an extracted archive in `.github/workflows/release.yml`.
- **Verification coverage:** `c_api_self_test` and `c_api_cli_parity` (`306` checks) run on all 7 CI targets: decode and sample-accurate seek parity against `takc` are verified across all 35 committed `.takx` vectors, 96 invalid fixtures are rejected (including `v2_1_1/invalid`), and byte-identical encode parity against `takc` is verified at `-p0`..`-p4m` plus `-p2e`/`-p2m` (`100` stream/preset pairs, including compact non-`Int16` and float conformance vectors at `-p3`/`-p4`/`-p4m`, plus `takx_to_wav`). `fuzz_takx_c_decode` fuzzes both decode and encode (with roundtrip decode and seek verification) through `takx.h`.
- **Example:** See [`examples/takx_to_wav.c`](examples/takx_to_wav.c) (compiled as strict C11 in CI across all 7 targets, and built/run from every extracted release archive using `pkg-config` on Linux/macOS and `cl.exe` on Windows):

```sh
# From an extracted release archive (or an installed --component takx_mit prefix):
sdk=/path/to/takx-linux-x64
cc -std=c11 -Wall -Wextra "$sdk/examples/takx_to_wav.c" \
  $(PKG_CONFIG_PATH="$sdk/lib/pkgconfig" pkg-config --cflags --libs takx) \
  -Wl,-rpath,"$sdk/lib" -o takx_to_wav
./takx_to_wav input.takx output.wav
```

---

## Verification

Run every registered local CTest target (some need `ffmpeg` or `TAKX_BUILD_EXAMPLES=ON`):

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

### Verification Suite Inventory (Measured Check Counts on `2.12.0`)

Every test script ends with the number of its checks, most of them as `SUMMARY [<suite>]: PASS=..., FAIL=..., TOTAL=...`. All counts below are recorded from GitHub Actions CI runs in [`docs/VERIFICATION.md`](docs/VERIFICATION.md):

| Suite | Executed Checks | Where It Runs | Coverage |
| :--- | ---: | :--- | :--- |
| `tests/unit/` (`cpp_unit_tests`) | `83` | CTest (`ci.yml` all 7 targets + sanitizers) | C++20 unit tests: rANS modes/tables, `2.6.0` encoder search/carry-over/8-bit low-SR tests (`test_encoder_v260.cpp`), `2.9.0` Toeplitz DP border-autocorrelation and `Float32`/`Float64` 8,192-sample frame-cap/C-API parity tests (`test_encoder_v290.cpp`), `2.10.0` DP `pref_r`/batched Levinson SIMD-vs-scalar parity, `2.11.0` `-p4m` Huber-NLMS polish round-trip/determinism, `2.11.1` pinned output-path tests (`test_pinned_output_paths.cpp`: rANS mode-2 negative escapes and exact IEEE-754 Burg `f_sq` summation order), `2.12.0` AVX2/NEON/cache differential parity and `ProbeEvalCache` `prog_rev` tests (`pr83_probe_eval_cache_prog_rev`), predictors/NLMS/decorr, `lpc_fwd_i32`/IRLS/NLMS encode-range SIMD-vs-scalar parity, FFT autocorr & work counter (incl. rANS planning ops), deterministic math & SIMD double bit-identity, `--recover` & `SeekTable` resync, security hardening, `FrameEncoder`, KATs, cleanup guards, a worker pool that cannot start all its threads (`test_worker_pool.cpp`), spec parity, malformed headers |
| `tests/test_conformance.py` | `611` | CTest (`ci.yml` AVX2 & `TAKX_DISABLE_SIMD=1` + sanitizers) | Normative TAK-X (TKX2/TKXC) vectors: 25 valid feature vectors + 111 invalid vectors (`R8.1`–`R8.96` & sub-conditions) + 16 pinned `v2.1.1` (`31a6b3b`) backwards-compat vectors (incl. `.takxc` & seek) |
| `tests/reference_decoder.py` | `162` | CTest (`ci.yml`) | Independent pure-Python TAK-X decoder written directly from [docs/TAKX_FORMAT.md](docs/TAKX_FORMAT.md) verifying all 25 valid, 111 invalid, and 16 pinned `v2.1.1` vectors |
| `tests/test_stream_hashes.py` | `94` | CTest (`ci.yml` all 7 targets) | Deterministic encoder stream-hash manifest (39 pinned SHA-256 hashes incl. `-pMax` and hybrid `-lossy3`, both scalar `TAKX_DISABLE_SIMD=1` and default SIMD, with zero per-OS overrides across all 7 CI targets, plus thread determinism & round-trip) |
| `tests/test_tak_compat_extended.py` | `80`–`97` (`SKIP=2`–`3`) | CTest (`ci.yml`) | TAK 2.3.3 `--seek` (`-st`, sync-search, hybrid), `-tn1/-tn4/-tn8`, all 17 presets, 8-bit 96 kHz hybrid, CLI edge cases, atomic outputs, fixture properties, UTF-8 filenames (`97` when `Takc.exe` present; `80` without `Takc.exe`) |
| `tests/test_takx.py` | `99` | CTest (`ci.yml`) | TAK-X v2/v2.1 `Int8..32`, `Float32/64` (incl. NaN/Inf/`-0.0`), 16 ch, 384 kHz, RF64, `--seek`, `--recover` byte-flip recovery, hybrid `.takxc`, pipes, 11 fresh-encode `reference_decoder.py` cross-checks |
| `tests/test_multiformat.py` | `61` (`42` native-only) | CTest (`ci.yml`) | Native FLAC/QOA/G.711/ADPCM/containers, `.tak` <-> `.takx` APEv2/TagMeta tags, pipes + FFmpeg bridge checks |
| `tests/test_decorrelation_fixtures.py` | `4` | CTest (`ci.yml`) | Reference `Takc.exe` MD5 parity on stereo decorrelation modes 4–7 beyond `int16` |
| `tests/test_loud_stereo.py` | `36` (`48` with `Takc.exe`) | CTest (`ci.yml`) + `matrix_compat.yml` | High-amplitude 16/24-bit stereo decorrelation regression across presets `-p0`/`-p2`/`-p4` |
| `tests/test_roundtrip.py` | `810` | CTest (`ci.yml`) | TAK 2.3.3 self round-trip across 5 sample rates × 3 ch configs (`1`/`2`/`6` ch) × 3 bit depths × 6 signals × 3 presets |
| `tests/test_decoder_matrix.py` | `270` | `matrix_compat.yml` (Linux + Wine w/ `Takc.exe`) | Reference `Takc.exe` encode -> `takc` decode bit-exact PCM & header check |
| `tests/test_encoder_matrix.py` | `810` | `matrix_compat.yml` (3 shards, Linux + Wine) | `takc` encode (`-p0`/`-p2`/`-p4`) -> Reference `Takc.exe` decode bit-exact check |
| `tests/takdecomp_matrix.sh` | `69` | `matrix_compat.yml` (Linux + Wine) | Reference `Takc.exe` cross-check (incl. `-st` `TKST` and `-lossy3`), CRC/MD5 corruption rejection, exit codes, `-v`, `-fi`, `-ihs` |
| `tests/fuzz/` + `tests/test_sanitizers.py` | `35` (`336` fuzz streams) + `712` corpus replays | CTest (`ci.yml` sanitizers + `fuzz.yml`) | 7 libFuzzer targets (`takx`, `takxc`, `tak`, `io`, `tags`, `takx_encode`, `takx_c_decode`) with 116 committed seeds (incl. 5 `.takx`+`.takxc` pairs, 30 encoder seeds covering mono/stereo/3-ch multi-frame `-p0`..`-p4m`, and 33 C-API/tag-rewrite seeds), CRC-repairing mutators, `-fsanitize=fuzzer-no-link`, deterministic corpus replay (`163`/`146`/`17`/`136`/`24`/`30`/`196`), scheduled weekly libFuzzer workflow (`fuzz.yml`), and ASan+UBSan hostile suite (`0` sanitizer hits) |
| `tests/c_api/` + `tests/test_c_api.py` | `1` self-test + `306` parity checks | CTest (`ci.yml` all 7 targets + sanitizers + coverage) | Plain C11 API self-test (`c_api_self_test`) and CLI-parity suite (`c_api_cli_parity`): seekable/unseekable decode & seek-check across all 35 committed `.takx` vectors, rejection of all 96 invalid fixtures (incl. `v2_1_1/invalid`), `takx_to_wav` check, and 100 encoded stream/preset pairs at `-p0`..`-p4m` + `-p2e`/`-p2m` byte-identical to `takc` |
| `examples/library_example.cpp` + `examples/takx_to_wav.c` | `1` (+ `takx_to_wav` C11 build/parity) | CTest (`ci.yml` + Linux/macOS/Windows consumer jobs) | C++20 `takx::takx_core` + `takx::tak_io` round-trip and C11 `takx.h` decoder example (CTest, `find_package`, `FetchContent`, MIT-only `--component takx_mit`, shared library `libtakx`, and `pkg-config` check) |
| `tests/test_takx_tag.py` (`takx_tag_suite`) | `16` | CTest (`ci.yml` all 7 targets + coverage + `release.yml` smoke) | Lossless tag editing via `takx_tag` / `takx_rewrite_tags()`: raw `kChunkAudioFrame` bytes & PCM MD5 unchanged, no-op byte-identical, in-place `-i` replace, `--clear` restores original, corrupt CRC rejected, a file with data after the stream is refused and left as it is; 3 artists, 2 pictures, and a text of 100 lines are the same after an edit of another tag |
| `bindings/python/test_takx_python.py` (`python_bindings_suite`) | `41` | CTest (`ci.yml` Linux x64, Windows x64, macOS ARM64 with `TAKX_BUILD_SHARED=ON`) | Python `ctypes` wrapper over `libtakx` / `takx.dll`: all 35 committed conformance `.takx` vectors match `takc -d -noc` PCM byte-for-byte, plus seek, encode with tags, and `rewrite_tags` |
| `tests/test_pinned_output_paths.py` (`pinned_output_paths`) | `9` | CTest (`ci.yml` all 7 targets + coverage) | Deterministic 24-bit stereo 48 kHz waveform pinning `-p4`/`-p4m` stream hashes, roundtrip, SIMD/scalar parity, and `-tn1`/`-tn4` determinism for the `a0d0573` rANS mode-2 negative-escape and Burg `f_sq` paths missed by `stream_hashes.json` |
| `tests/test_folder_convert.py` (`folder_convert_suite`) | `104` | CTest (`ci.yml` all 7 targets + coverage) + all 7 unpacked release packages | Converting 200 files to `.takx` or `.tak`, and again after changes: what is converted, kept, and refused, `--verify` on damaged outputs, correction files, pictures over the size limit, moved folders, refused options, and a run that is killed |
| `tests/test_folder_decode.py` (`folder_decode_suite`) | `326` | CTest (`ci.yml` all 7 targets + coverage) + all 7 unpacked release packages | The way back to `.flac` and `.wav`: outputs that were edited or copied, both directions in one folder, samples that FLAC cannot hold, damage, a run that is interrupted, and several files at once with the same result as one after another |
| `tests/test_folder_prune.py` (`folder_prune_suite`) | `99` | CTest (`ci.yml` all 7 targets + coverage) + all 7 unpacked release packages | `--prune`: moved, renamed, and deleted sources, against the rules in this README; nothing that `takc` did not write is touched, also when it is killed or interrupted at each step |
| `tests/test_folder_source.py` (`folder_source_suite`) | `147`–`149` | CTest (`ci.yml` all 7 targets + coverage) + all 7 unpacked release packages | Damaged originals: they never replace a good copy, and `--verify --source` finds exactly those among 200 files; the printed commands run in a real shell |
| `tests/test_folder_record.py` (`folder_record_suite`) | `56` | CTest (`ci.yml` all 7 targets + coverage) + all 7 unpacked release packages; a library converted by the published 2.14.0 on Linux x64 | `--record`: among 200 originals of an old library exactly those with the audio of their copies are recorded, the others are named, and no other file changes; also when it is killed at each step |
| `tests/test_folder_restore.py` (`folder_restore_suite`) | `47` | CTest (`ci.yml` all 7 targets + coverage) + all 7 unpacked release packages | `--restore`: among 200 originals exactly the damaged ones whose copies are good are put back, compared with the files before the damage; edited, read-only, and linked originals and those with a bad copy stay as they are; also when it is killed at each step |
| `tests/test_folder_retag.py` (`folder_retag_suite`) | `66`–`72` | CTest (`ci.yml` all 7 targets + coverage) + all 7 unpacked release packages | New tags in a library: the audio of 200 copies is not encoded again and stays byte for byte, the tags are those of a fresh conversion; damaged sources and copies, a full disk, and a run that is killed at each step. `--speed` compares the time with a conversion at `-p4m` |
| `tests/test_folder_copy.py` (`folder_copy_suite`) | `63`–`66` | CTest (`ci.yml` all 7 targets + coverage) + all 7 unpacked release packages | `--copy-others`: a mixed folder with 200 files, a second run, edited copies, damaged originals, `--prune`, `--verify`, a full disk, and a run that is killed at each step |
| `tests/test_foreign_tags.py` (`foreign_tags_suite`) | `40`–`95` | CTest (`ci.yml` all 7 targets + coverage) + all 7 unpacked release packages | Tags and pictures of every format to `.takx` and on to `.flac`: files made by the test, by FFmpeg, and by `mutagen`, which also reads the result; what cannot be kept is named |
| `tests/library_memory/` (`library_memory_errors`, `library_memory_size`) | `205` places on Linux x64 + size | CTest (`ci.yml` all 7 targets) | The memory ends at ever later places while a file is written and read, and at each of the last eight: the library reports the error, and nothing of the output stays. When a table of the decoder gets no memory, that is an error too, and the next run works. Also the size of the static tables in a program that links the library |

### Source-Based Code Coverage (`llvm-cov`)

Measured in GitHub Actions CI on `87e96d1` ([Build & Test run `52701001247`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/52701001247), PR #125 of 2.18.0, `ubuntu-24.04`, Linux Clang `llvm-cov`, `-fprofile-instr-generate -fcoverage-mapping`, `RelWithDebInfo`, `2026-12-30`) across all 26 coverage CTest suites (excluding `tests/` and `examples/`, 62 files total — 60 containing executable lines/functions; `takx.h` and `version.hpp` have 0 functions), backed by [docs/assets/coverage_summary.json](docs/assets/coverage_summary.json), recorded in [`docs/VERIFICATION.md`](docs/VERIFICATION.md), and drift-checked by [tools/check_docs.py](tools/check_docs.py):

| Component | Files | Line Coverage | Function Coverage | Region Coverage | Branch Coverage |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `takx_core` (MIT) | `26` | `95.70%` (`28,874/30,172`) | `97.10%` (`703/724`) | `92.52%` (`15,817/17,095`) | `85.78%` (`11,024/12,852`) |
| `tak_compat` (LGPL-2.1+) | `23` | `91.74%` (`8,062/8,788`) | `94.83%` (`257/271`) | `89.86%` (`5,026/5,593`) | `82.02%` (`3,504/4,272`) |
| `tak_io` (MIT) | `7` | `84.59%` (`4,325/5,113`) | `98.18%` (`162/165`) | `82.65%` (`4,060/4,912`) | `69.16%` (`2,740/3,962`) |
| `cli` (LGPL-2.1+) | `6` | `84.43%` (`6,552/7,760`) | `95.04%` (`249/262`) | `84.40%` (`5,102/6,045`) | `72.35%` (`3,590/4,962`) |
| **Total (`include/` + `src/`)** | **`62`** | **`92.24%`** (`47,813/51,833`) | **`96.41%`** (`1,371/1,422`) | **`89.18%`** (`30,005/33,645`) | **`80.08%`** (`20,858/26,048`) |

- **CI log visibility & coverage:** `Linux x64 (GCC)`, `Linux ARM64 (GCC)`, and `macOS ARM64` run `ctest -V` and scalar `TAKX_DISABLE_SIMD=1` parity checks (`ubuntu-24.04-arm` also runs `tools/bench_arm64_decode.py`); `Linux ASan + UBSan Fuzzing (Clang)` runs unit tests, conformance vectors, fuzz corpus replay, and `test_sanitizers.py` with `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`; `Code Coverage (Linux Clang llvm-cov)` builds with `-fprofile-instr-generate -fcoverage-mapping` and uploads `llvm-cov` reports; `find_package` (both full and `--component takx_mit` MIT-only) and `FetchContent` consumer jobs run across Linux, macOS, and Windows; and `TAK 2.3.3 Reference Compatibility` runs all reference suites under Wine against SHA-256-pinned `Takc.exe` 2.3.3.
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
├── cmake/                      # CMake package config (`takxConfig.cmake.in`) & `pkg-config` (`takx.pc.in`)
├── docs/
│   ├── TAKX_FORMAT.md          # Normative TAK-X v2 / v2.1 (TKX2 / TKXC) format specification
│   ├── takx_rans_tables.json   # Frozen 7,680-value normative rANS frequency tables (SHA-256 pinned)
│   ├── TAK_FORMAT.md           # TAK 2.3.3 format implementation notes (LGPL-2.1-or-later)
│   ├── EXPERIMENTS.md          # Numbered compression & performance experiment log
│   ├── CONFORMANCE.md          # Living conformance & hardening ledger (Rule 14 statuses)
│   ├── VERIFICATION.md         # CI and local verification ledger & owner decisions
│   ├── REPOSITORY_SETTINGS.md  # GitHub branch-protection & repository settings `gh api` reference
│   └── assets/                 # Generated light/dark SVG + PNG benchmark charts & JSON data
├── examples/
│   ├── library_example.cpp     # C++20 library consumer example (compiled & run by CI)
│   ├── takx_to_wav.c           # C11 `takx.h` streaming decoder example (compiled & run by CI)
│   ├── find_package_consumer/  # Installed `find_package(takx CONFIG)` consumer test
│   └── fetchcontent_consumer/  # `FetchContent` consumer & top-level gating test
├── include/
│   ├── takx/                   # TAK-X public headers, SIMD/worker/psycho/MD5/byte_reader, version.hpp (MIT)
│   ├── tak_io/                 # Multi-format transcoder public header (MIT)
│   ├── tak_encoder/            # TAK 2.3.3 encoder, FrameEncoder & MD5 headers (LGPL-2.1-or-later)
│   └── tak_decoder/            # TAK 2.3.3 decoder, SIMD dot/reconstruct & SeekIndex headers (LGPL-2.1-or-later)
├── src/
│   ├── takx/                   # TAK-X predictor, Huber-NLMS, LTP, OMP, rANS codec (MIT)
│   ├── io/                     # Built-in FLAC/QOA/G.711/ADPCM/containers + FFmpeg bridge (MIT)
│   ├── tak_compat/             # TAK 2.3.3 encoder & decoder compatibility core (LGPL-2.1+)
│   └── cli/                    # Unified `takc` CLI front-end (LGPL-2.1+)
├── tests/
│   ├── unit/                   # Zero-dependency C++20 unit tests (`takx_unit_tests`)
│   ├── c_api/                  # C11 API self-test & CLI-parity driver (`takx_c_api_tests`)
│   ├── conformance/            # Normative TAK-X valid/invalid vectors & manifest.json
│   ├── run_all.py              # Cross-platform Python verification runner (Windows/Linux/macOS)
│   ├── run_all.sh              # POSIX shell verification runner
│   └── ...                     # TAK-X, conformance, multi-format, sanitizer, & reference suites
└── tools/
    ├── benchmark.py            # Reproducible compression & decode throughput benchmark script
    ├── bench_public.py         # Public CC0/PDM CI benchmark runner & README table generator
    ├── bench_timing.py         # AB/BA interleaved median-of-N encode/decode speed ratio runner
    ├── public_corpus.json      # Pinned CC0/PDM tracks, SHA-256s, and comparison tool manifests
    ├── bench_arm64_decode.py   # Hosted-runner ARM64 NEON-vs-scalar decode benchmark script
    ├── generate_chart.py       # Light/dark SVG & PNG benchmark chart generator
    ├── check_docs.py           # Benchmark math, public-table drift, version, chart, fixture, & SPDX checker
    └── trace_bits.py           # TAK bitstream bit-budget analyzer
```

---

## Limitations

- **ARM64 SIMD coverage:** NEON accelerates the encoder of `-p0` for 16- and 24-bit stereo, TAK-X LPC synthesis (`i16`/`i32`), forward residual (`i16`/`i32`), non-contracted double IRLS residual/Gram accumulation, non-contracted radix-2 FFT autocorrelation butterflies, decorrelation FIR, legacy 64-tap NLMS decode, Cascaded Huber-NLMS (`B in {1, 4, 8}`, temporal `16..512` and cross-channel `32/64` taps) and resumable Huber-NLMS encode ranges, little-endian PCM packing (`Int16` mono/stereo, `Int24` stereo, `Int32` stereo), double autocorr/Burg, and TAK 2.3.3 `dot_i16` & `Int16` mono/stereo packing. The following paths remain scalar C++20 on ARM64:
  - *TAK-X:* rANS entropy encode/decode (scalar on all architectures, except that `-p0` on x64 prepares the symbols with AVX2), fractional-delay LTP and sparse LPC stages (scalar on all architectures), PCM packing for `Int8`, `Float32`, `Float64`, `Int24`/`Int32` mono, and `>2`-channel layouts, forward LPC when shifted samples exceed `int32` or the 61-bit accumulator guard, and Huber-NLMS configurations outside the NEON fast paths (`B = 1` with `T > 16` or cross-channel `B = 1`).
  - *TAK 2.3.3 compatibility core:* subframe LPC reconstruction (`reconstruct_subframe_i32`/`i64`), encoder residual calculation (`calc_residual`), stereo decorrelation modes 4–7 FIR, and entropy block cost estimation.
- **High-preset encode speed:** High presets favor compression ratio over encode speed (historical `2.1.0` laptop run: `-p0` `115.9x`, `-p1` `9.5x`, `-p3` `0.8x`, `-p4m` `0.2x` RT; vs `2.4.0`, v1 MACs fell `3.03x` at `-p3` and `3.22x` at `-p4m`, excluding `FastRans16` planning). CI interleaved `takc`-vs-`takc` ratios (`timing.yml`, Corpus v1, `>1.00x` = faster):

  | Comparison | Commit | CI Timing Run | `-p0` Enc | `-p1` Enc | `-p2` Enc | `-p3` Enc | `-p4` Enc | `-p4m` Enc | Decode Range | Archive |
  | :--- | :--- | :--- | ---: | ---: | ---: | ---: | ---: | ---: | :--- | :--- |
  | `v2.6.0` vs `v2.5.1` | `b887f07` | [`49004866483`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49004866483) | `1.0186x` | `0.9724x` | `0.9643x` | `1.0863x` | `0.9457x` | `0.9765x` | `0.9732x`–`1.0172x` | [JSON](docs/assets/experiments/timing_v260_vs_v251_49004866483.json) |
  | `v2.7.0` vs `v2.6.0` (manual) | `559883b` | [`50317976019`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50317976019) | `1.2940x` | `1.2062x` | `1.5346x` | `1.6485x` | `1.6790x` | `2.0554x` | `0.9990x`–`1.0371x` | [JSON](docs/assets/experiments/timing_v270_vs_v260_50317976019.json) |
  | `v2.7.0` vs `v2.6.0` (tag) | `559883b` | [`50334742508`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50334742508) | `1.4109x` | `1.1879x` | `1.4935x` | `1.6249x` | `1.7212x` | `2.1740x` | `0.9794x`–`1.0239x` | [JSON](docs/assets/experiments/timing_v270_vs_v260_50334742508.json) |
  | `v2.8.0` vs `v2.7.0` | `9b485b9` | [`50419042408`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50419042408) | `1.0015x` | `1.0111x` | `1.0037x` | `1.0035x` | `1.0030x` | `1.0037x` | `0.9876x`–`1.0076x` | [JSON](docs/assets/experiments/timing_v280_vs_v270_50419042408.json) |
  | `v2.9.0` vs `v2.8.0` (manual) | `c67564c` | [`50440852056`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50440852056) | `1.0227x` | `0.8504x` | `0.9468x` | `0.9491x` | `0.9772x` | `0.9596x` | `0.9738x`–`1.0414x` | [JSON](docs/assets/experiments/timing_v290_vs_v280_50440852056.json) |
  | `v2.9.0` vs `v2.8.0` (tag) | `c67564c` | [`50448766261`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50448766261) | `1.0171x` | `0.8222x` | `0.9551x` | `0.9677x` | `0.9806x` | `0.9596x` | `0.9787x`–`1.0164x` | [JSON](docs/assets/experiments/timing_v290_vs_v280_50448766261.json) |
  | PR #51 vs `v2.8.0` (`-p1` fix) | `5b15b09` | [`50467162283`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50467162283) | `1.0218x` | `1.0681x` | `1.0421x` | `1.0154x` | `1.0095x` | `0.9797x` | `0.9753x`–`1.0123x` | [JSON](docs/assets/experiments/timing_v2100_p1_run2_vs_v280_50467162283.json) |
  | `v2.10.0` vs `v2.9.0` (manual) | `9560e01` | [`50486061584`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50486061584) | `1.0384x` | `1.3748x` | `1.1187x` | `1.0758x` | `1.0529x` | `1.0428x` | `0.9982x`–`1.0073x` | [JSON](docs/assets/experiments/timing_v2100_vs_v290_50486061584.json) |
  | `v2.10.0` vs `v2.9.0` (tag) | `9560e01` | [`50494097732`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50494097732) | `1.0262x` | `1.3836x` | `1.1213x` | `1.0743x` | `1.0481x` | `1.0344x` | `0.9940x`–`1.0031x` | [JSON](docs/assets/experiments/timing_v2100_tag_vs_v290_50494097732.json) |
  | PR #53 vs `v2.10.0` (run 1) | `5efe192` | [`50522206203`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50522206203) | `1.0825x` | `1.2210x` | `1.3752x` | `1.3577x` | `1.3514x` | `1.5207x` | `0.9895x`–`1.0215x` | [JSON](docs/assets/experiments/timing_pr53_5efe192_vs_v2100_50522206203.json) |
  | PR #53 vs `v2.10.0` (run 2) | `915b727` | [`50528176822`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50528176822) | `1.1038x` | `1.1969x` | `1.2897x` | `1.2991x` | `1.3205x` | `1.4584x` | `0.9933x`–`1.0264x` | [JSON](docs/assets/experiments/timing_pr53_915b727_vs_v2100_50528176822.json) |
  | Item 7 vs `36d8df3` (`-51,580` B `-p4m`) | `39592e4` | [`50543378401`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50543378401) | `0.9952x` | `1.0049x` | `1.0005x` | `1.0047x` | `0.9949x` | `0.9422x` | `0.9754x`–`1.0230x` | [JSON](docs/assets/experiments/timing_item7_39592e4_vs_36d8df3_50543378401.json) |
  | `v2.11.0` vs `v2.10.0` (manual) | `37adde8` | [`50576088812`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50576088812) | `1.0886x` | `1.2454x` | `1.3749x` | `1.3673x` | `1.3656x` | `1.4545x` | `0.9987x`–`1.0250x` | [JSON](docs/assets/experiments/timing_v2110_vs_v2100_50576088812.json) |
  | `v2.11.0` vs `v2.10.0` (tag) | `37adde8` | [`50583603711`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50583603711) | `1.0904x` | `1.2235x` | `1.3737x` | `1.3578x` | `1.3548x` | `1.4349x` | `0.9922x`–`1.0196x` | [JSON](docs/assets/experiments/timing_v2110_tag_vs_v2100_50583603711.json) |
  | PR #83 vs `v2.11.1` (run 1, `EPYC 9V45`) | `8c516a3` | [`50919534440`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50919534440) | `1.1520x` | `1.2033x` | `1.2322x` | `1.2572x` | `1.2528x` | `1.1885x` | `1.0089x`–`1.0916x` | [JSON](docs/assets/experiments/timing_pr83_8c516a3_vs_v2111_50919534440.json) |
  | PR #83 vs `v2.11.1` (run 2, `EPYC 9V45`) | `8c516a3` | [`50919538853`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50919538853) | `1.1448x` | `1.2060x` | `1.2413x` | `1.2457x` | `1.2585x` | `1.1891x` | `1.0271x`–`1.0819x` | [JSON](docs/assets/experiments/timing_pr83_8c516a3_vs_v2111_50919538853.json) |
  | PR #83 vs `v2.11.1` (run 3, `EPYC 9V45`) | `8c516a3` | [`50919543490`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50919543490) | `1.1464x` | `1.2138x` | `1.2536x` | `1.2483x` | `1.2600x` | `1.1866x` | `0.9755x`–`1.1038x` | [JSON](docs/assets/experiments/timing_pr83_8c516a3_vs_v2111_50919543490.json) |
  | PR #83 vs `v2.11.1` (run 4, `EPYC 9V74`) | `8c516a3` | [`50919548005`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50919548005) | `1.1775x` | `1.2256x` | `1.2472x` | `1.2547x` | `1.2824x` | `1.2111x` | `1.0082x`–`1.0924x` | [JSON](docs/assets/experiments/timing_pr83_8c516a3_vs_v2111_50919548005.json) |
  | `v2.20.0` vs `v2.19.0` (`Intel(R) Xeon(R) 6975P-C`) | `4c98e48` | [`53251794730`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/53251794730) | `3.5526x` | `1.7692x` | `1.5710x` | `1.5484x` | `1.3274x` | `1.4426x` | `1.0388x`–`1.1052x` | [JSON](docs/assets/experiments/timing_v2200_vs_v2190_53251794730.json) |
- **Format ecosystem:** `.takx` (`TKX2`) is a custom format; this repository provides both a C++20 library and an MIT-licensed C11 API ([`include/takx/takx.h`](include/takx/takx.h), optional shared library `takx::takx`, `pkg-config`), a standalone lossless tag editor ([`tools/takx_tag.c`](tools/takx_tag.c)), a Python `ctypes` binding ([`bindings/python/`](bindings/python/), with prebuilt Linux x64, Linux ARM64, Windows x64, and macOS ARM64 wheels bundling the MIT shared library published on GitHub Releases starting with `v2.12.0` — not published to PyPI and not attached to `v2.11.1` or earlier), and an independent Python reference decoder (`tests/reference_decoder.py`) for player plug-ins and language bindings, but no third-party audio player or upstream FFmpeg demuxer/decoder ships `.takx` support out of the box.
- **Optional runtime FFmpeg dependency:** Built-in Tier-1 codecs (`--backend=native`) need no external tools, but Tier-2 formats (`WavPack`, `ALAC`, `TTA`, `APE`, `MP3`, `Opus`, `Vorbis`, `AAC`, `AC-3`, `E-AC-3`, `MP2`, `WMA`) require `ffmpeg` and `ffprobe` on `PATH` at runtime.
- **TAK 2.3.3 compatibility scope:** Interoperability with Reference `Takc.exe` is verified across standard 8/16/24-bit, 1, 2, and 6 channels, 44.1–192 kHz matrices, decorrelation fixtures, `-st` (`TKST`) / `-lossy3` / `-p5` extensions, and integrity checks, but because TAK 2.3.3 has no public specification, exhaustive conformance with every undocumented edge case of the proprietary binary is not claimed.
- **Fuzzing scope:** Seven libFuzzer targets (`tests/fuzz/`: four core/container decoders, `fuzz_tags` for the tags of other formats, `fuzz_takx_encode` covering 1–6 ch, `Int8`/`16`/`24`/`32` & `Float32`, sample rates, stereo/wide-weighted multi-frame inputs across all presets `-p0`..`-p4m`, bit-exact roundtrip, and 1- vs 4-thread byte determinism, and `fuzz_takx_c_decode` fuzzing decode, encode, and `takx_rewrite_tags` through the C11 API) with 116 committed regression, container, encoder, C-API, tag, tag-rewrite, and concatenated `.takx`+`.takxc` hybrid-pair seeds (plus CRC-repairing `LLVMFuzzerCustomMutator` on `fuzz_takx_decode` and `fuzz_takxc_decode` and `-fsanitize=fuzzer-no-link` library instrumentation) replay deterministically via CTest and run weekly in CI at release depth (`.github/workflows/fuzz.yml`, ten minutes per target and half an hour per `fuzz_takx_encode` shard; post-speed-up 30-min manual `fuzz_takx_encode` run [`50317980216`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50317980216) on tagged `v2.7.0` `559883b` (only `fuzz_takx_encode` active; the 4 decoder/IO jobs were skipped by `target_filter`) across 4 isolated preset-balanced lanes / 10 workers executed `4,059` inputs with `0` crashes, `0` mismatches, and `0` timeouts, reaching `>= 100` multi-frame inputs on every preset: `p0=577/2341`, `p1=196/1107`, `p2=187/197`, `p3=130/135`, `p4=166/169`, `p4m=107/110` — at `-p2` and above, coverage was predominantly mono (stereo-seeded lanes contributed only `23` multi-frame inputs at `-p2` vs `164` mono-lane, `9` at `-p4` vs `157` mono-lane, and `17` at `-p4m` vs `90` mono-lane; `-p3` had no stereo-seeded lane, and `2.7.0` did not log per-channel counts), preceded by `fuzz_takx_encode`-only 30-min runs [`50309113684`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50309113684) on `30f1706` and [`50301762150`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50301762150) on `18fd30e`; pre-speed-up manual 600 s/target run [`50224091230`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50224091230) on `c0b5f4d` — prior to PR #40's encoder kernel rewrite — executed `4,794,588` total runs with `0` crashes and `0` mismatches, including `fuzz_takx_encode` `4,622` runs / `cov: 16141` / `ft: 63858`; scheduled `schedule`-event run [`49147996280`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49147996280) on `7544181` / `v2.6.0` executed `1,094,415` runs in `121 s`/target; manual 601 s `fuzz_takx_c_decode` run [`50344178448`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50344178448) on `f4c26d8` executed `1,945,918` runs with `0` crashes, `cov: 5121`, `ft: 16016`, `rss: 478Mb`; updated `2.8.0` runs include the 30-min sharded `fuzz_takx_encode` run [`50382788660`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50382788660) on `44b2ecf` (`9/9`, `0` skipped, `7` shards / `30` workers, `22,483` inputs, `10,411` multi-frame, `max_rss_mb=900`, `0` crashes/mismatches, stereo/wide `>=2`-ch multi-frame: `p0=2,902`, `p1=556`, `p2=606`, `p3=496`, `p4=535`, `p4m=458`) and the `600 s` extended encode+decode `fuzz_takx_c_decode` run [`50396405626`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50396405626) on `9aeb99a` (`168,089` runs, `cov: 16,329`, `ft: 64,142`, `rss: 538 MB`, `0` crashes), plus tagged `v2.8.0` `9b485b9` runs [`50420692561`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50420692561) (`fuzz_takx_encode`, 30 min, 7 shards / 30 workers, `14,517` inputs, `max_rss_mb=666`, `0` crashes, stereo/wide `>=2`-ch multi-frame: `p0=1,711`, `p1=398`, `p2=371`, `p3=493`, `p4=740`, `p4m=362`) and [`50419045874`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50419045874) (`fuzz_takx_c_decode`, `601 s`, `286,632` runs, `cov: 16,575`, `ft: 67,530`, `rss: 558 MB`, `0` crashes), plus `v2.9.0` `c67564c` post-release runs [`50460292663`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50460292663) (`fuzz_takx_encode` on `c67564c`, 30 min, 7 shards / 30 workers, `10,868` inputs, `max_rss_mb=678`, `0` crashes, stereo/wide `>=2`-ch multi-frame: `p0=989`, `p1=272`, `p2=249`, `p3=569`, `p4=647`, `p4m=442`) and [`50460295065`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50460295065) (`fuzz_takx_c_decode` on `c67564c`, `601 s`, `197,193` runs, `cov: 16,814`, `ft: 68,304`, `rss: 561 MB`, `0` crashes)), supplemented by `tests/test_sanitizers.py` under ASan+UBSan; continuous 24/7 OSS-Fuzz integration is not configured.

---

## Development Approach

The repository owner designs, specifies, and verifies the codec architecture, bitstream formats, and performance targets, and directs AI coding agents through the implementation. Code changes are validated in CI against automated bit-exactness suites, ASan/UBSan sanitizer and libFuzzer checks, and TAK 2.3.3 reference interoperability tests (recorded in [`docs/VERIFICATION.md`](docs/VERIFICATION.md)).

---

## License & Relationship to TAK

### Licensing Layout

GitHub's repository sidebar displays **MIT** because of the root [LICENSE](LICENSE) file, but this repository contains **both MIT and GNU LGPL-2.1-or-later components**:

- **MIT License ([LICENSE](LICENSE))** — `include/takx/` (including `md5.hpp`, `byte_reader.hpp`, `simd_primitives.hpp`, `psycho.hpp`, `worker_pool.hpp`, `det_math.hpp`), `src/takx/` (including `takx_psycho.cpp`), `include/tak_io/`, `src/io/`, `examples/`, `cmake/`, original test/tool/fuzz suites and deterministic synthetic fixtures (`tests/unit/`, `tests/c_api/`, `tests/conformance/`, `tests/fuzz/fuzz_takx_decode.cpp`, `tests/fuzz/fuzz_takxc_decode.cpp`, `tests/fuzz/fuzz_takx_encode.cpp`, `tests/fuzz/fuzz_takx_c_decode.cpp`, `tests/fuzz/fuzz_io_containers.cpp`, `tests/fuzz/fuzz_tags.cpp`, `tests/fuzz/fuzz_replay_main.cpp`, `tests/fuzz/corpus/`, `tests/fixtures/wavs/`, `tests/fixtures/ref/*.tak` regenerated from those MIT synthetic WAVs via `tests/regenerate_ref_fixtures.py`, `tests/reference_decoder.py`, `tests/test_c_api.py`, `tests/test_conformance.py`, `tests/test_stream_hashes.py`, `tests/test_tak_compat_extended.py`, `tests/test_takx.py`, `tests/test_multiformat.py`, `tests/test_sanitizers.py`, `tests/run_all.py`, `tests/run_all.sh`, `tests/takdecomp_matrix.sh`, `tests/damage_tak.py`, `tests/make_wavs.py`, `tests/generate_fixture_wavs.py`, `tests/strip_wave_data.py`, `tests/wav_compare.py`, `tools/`), documentation (`README.md`, `docs/TAKX_FORMAT.md`, `docs/takx_rans_tables.json`, `docs/CONFORMANCE.md`, `docs/EXPERIMENTS.md`, `docs/assets/`, `CHANGELOG.md`, `CONTRIBUTING.md`, `SECURITY.md`), build/config files (`CMakeLists.txt`, `.clang-format`, `.clang-tidy`, `.gitignore`), and `.github/workflows/` are licensed under MIT.
- **GNU LGPL-2.1-or-later ([LICENSE-LGPL-2.1](LICENSE-LGPL-2.1))** — `include/tak_decoder/` (including `simd_dot.hpp`), `include/tak_encoder/`, `src/tak_compat/`, `src/cli/`, `docs/TAK_FORMAT.md`, `tests/fuzz/fuzz_tak_decode.cpp`, and the `Snesnopic/takdecomp` test scripts and fixtures (`tests/generate_test_wavs.py`, `tests/test_decoder_matrix.py`, `tests/test_decorrelation_fixtures.py`, `tests/test_encoder_matrix.py`, `tests/test_loud_stereo.py`, `tests/test_roundtrip.py`, `tests/data/decorrelation/*.tak`), which incorporate and extend code derived from [Snesnopic/takdecomp](https://github.com/Snesnopic/takdecomp) (Copyright (c) 2026 Snesnopic) and FFmpeg's TAK decoder (`libavcodec/tak*`, Copyright (c) 2012, 2015 Paul B Mahol).
- **Effective license of built binaries and CMake install components:**
  - **`takx::takx_core`**, **`takx::tak_io`**, and the optional shared **`takx::takx`** (`-DTAKX_BUILD_SHARED=ON`, `takx.pc`) (`cmake --install build --component takx_mit`) are standalone **MIT-licensed** libraries installing only MIT headers (`include/takx/takx.h` included) and `LICENSE`/`NOTICE` (verified automatically in CI across Linux, macOS, and Windows and by [tools/check_docs.py](tools/check_docs.py)).
  - **`takx::takdec_core`**, **`takx::takenc_core`**, and the unified **`takc` executable** (`--component takx_compat`) are governed by **GNU LGPL-2.1-or-later**. See [NOTICE](NOTICE) for full attribution details, the licensing evidence table, and LGPL-2.1 §6 static-linking compliance.

### Relationship to TAK

TAK (*Tom's lossless Audio Kompressor*) is a closed-source audio format created by Thomas Becker with no public specification. This project is an independent, unaffiliated open-source implementation. This repository ships none of Thomas Becker's binaries or SDK files; CI downloads `Takc.exe` at test time for interoperability verification, and the test fixtures in `tests/fixtures/ref/*.tak` are reference streams produced by `Takc.exe`.
