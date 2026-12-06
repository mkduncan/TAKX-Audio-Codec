# Changelog

All notable changes to **TAKX Audio Codec** are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and
version numbers correspond to `include/takx/version.hpp` and `CMakeLists.txt`.

## [Unreleased]

## [2.1.1] - 2026-12-06

### Added
- **Normative TAK-X specification and conformance suite**:
  - Rewrote `docs/TAKX_FORMAT.md` into a self-contained normative bitstream specification for `TKX2` (v2 / v2.1) and `TKXC` derived directly from the decoder, covering container framing, integer predictors, PARCOR/direct Q15 LPC, LTP, sparse LPC, legacy & Huber-NLMS, Modes 0–5 rANS (including the frozen Mode 4 table note), IEEE-754 Float32/Float64 layers, hybrid restoration, decoder pseudocode, and mandatory rejection rules.
  - Added 10 valid and 6 malformed conformance vectors under `tests/conformance/` (`tests/test_conformance.py`, 52 checks) registered in CTest and `tests/run_all.{py,sh}`.
- **Zero-dependency C++20 unit test suite (`takx_unit_tests`)**:
  - Added 21 C++20 unit tests under `tests/unit/` covering rANS modes/table invariants, predictor/NLMS/decorrelation invertibility, TAK `BitStreamWriter`/`BitStreamReader` boundaries, CRC-24, RFC 1321 MD5 test vectors, and malformed header / seek-table handling. Runs on every CI target and under ASan+UBSan.
- **Standalone MIT `takx::takx_core` and `takx::tak_io` libraries**:
  - Added a fresh RFC 1321 MIT MD5 implementation (`include/takx/md5.hpp`), moved owner-authored psychoacoustics to `src/takx/takx_psycho.cpp`, relicensed the 4 owner-authored shared runtime files (`simd_dot.hpp`, `psycho.hpp`, `worker_pool.hpp`, `takx_psycho.cpp`) to MIT, and removed all `takenc_core` link dependencies from `takx_core` and `tak_io` (enforced by `tools/check_docs.py`).
- **CMake library consumer packaging**:
  - Added `takx::` library aliases, `install(EXPORT takxTargets NAMESPACE takx::)`, `takxConfig.cmake`, `takxConfigVersion.cmake`, and `PROJECT_IS_TOP_LEVEL` gating for `TAKX_BUILD_*` and `TAKX_INSTALL` (with CMake 3.16–3.20 fallback).
  - Added standalone `examples/find_package_consumer/` and `examples/fetchcontent_consumer/` verification projects tested in CI.
- **Visual benchmark chart and automated drift checks**:
  - Added `docs/assets/benchmark_studio.json` and `tools/generate_chart.py` generating light, dark, and adaptive SVG plus PNG studio compression charts directly from measured byte totals.
  - Added `tools/check_docs.py` verifying version consistency (including release tag matching), README and `EXPERIMENTS.md` benchmark arithmetic, chart freshness, MIT fixture integrity, and SPDX headers.
- **Deterministic MIT fixture WAV generator (`tests/generate_fixture_wavs.py`)** replacing unattributed WAV fixtures with reproducible synthetic signals (`--check` verified in CI).
- **Static analysis and CI security hardening**:
  - Added `.clang-tidy` (enforced with `--warnings-as-errors='*'`), pinned `clang-format` (23.1.5) CI check with `.git-blame-ignore-revs`, CodeQL C++ workflow (`.github/workflows/codeql.yml`), Dependabot (`.github/dependabot.yml`), SHA-256-keyed `TAK_2.3.3.zip` caching in `matrix_compat.yml`, tag-vs-version pre-flight check in `release.yml`, and full commit-SHA pinning on all third-party GitHub Actions.

### Changed
- Split the three largest source files (`src/takx/takx_predictor.cpp`, `src/io/audio_transcoder.cpp`, and `src/cli/takc.cpp`) into focused DSP, per-format codec/container, and CLI handler modules while preserving byte-identical bitstreams (78/78 baseline hashes verified identical).
- Added LGPL-2.1 §2(b) upstream copyright holders, owner copyright lines, and modification notices across all remaining LGPL-2.1-or-later files (`takdec_core`, `takenc_core`, `src/cli/`).
- Rewrote the `README.md` opening for clarity, neutralized promotional prose in `docs/TAK_FORMAT.md`, cleaned leftover `takdecomp` log labels in `tests/takdecomp_matrix.sh`, and calmed exclamatory comments across `include/` and `src/`.

### Fixed
- Shipped CLI version banner and help text reading from `include/takx/version.hpp` (bringing release binaries in line with `main` after `v2.1.0`).
- Translated POSIX paths via `winepath -w` when invoking `Takc.exe` under Wine in reference compatibility tests.
- Reconciled exact 3-decimal arithmetic (`-3.152 pp`, `60.55%`, etc.) and TAK 2.3.3 compatibility scope wording in `docs/EXPERIMENTS.md`, corrected PARCOR precision wording (`Q13/Q15`) in `README.md`, and documented the multi-config MSVC example path.
- Resolved 19 `clang-tidy` findings across `src/`, `include/`, and `tests/unit/` (unchecked `std::atoi`, redundant copies/allocations, `constexpr` CRC-32 table, and a branch-guarded move warning in `src/takx/takx_codec.cpp`).
- Eliminated a Windows MSVC stack overflow (`STATUS_STACK_OVERFLOW`) during lazy initialization of the Mode 4/5 static rANS tables in `include/takx/takx_rans.hpp` by constructing them in-place in static storage instead of returning ~1 MiB arrays by value.

## [2.1.0] - 2026-12-05

### Added
- **TAK-X v2.1 predictor and entropy extensions** (backwards-compatible with `TKX2` v2 streams):
  - Mode 5 `FastRans16` 4-way interleaved rANS with 16-bit renormalization, branchless Mag+Sign decoding, 8 KiB L1-resident LUTs, and Viterbi-DP partitions (`{16, 32, 64, 128}`).
  - Exact causal Covariance Cholesky IRLS-L1 estimator with Q15 companded PARCOR and direct Q15 dense LPC (`<= 252` taps), plus hard-clipping `RangeClamp`.
  - Cascaded block-tiled division-free Q15 Huber-NLMS (`0..4` stages, `16..512` temporal + `32/64` non-causal cross-channel taps, `B in {1, 4, 8}`).
  - Pre-whitened IRLS-L1 stereo cross-channel FIR up to 31 taps and up to 16 DP variable-boundary subframes.
- **TAK 2.3.3 compatibility encoder/decoder enhancements**:
  - Block-8 triangular lookahead AVX2 LPC reconstruction, AVX2 decorrelation FIR, vectorized stereo/mono PCM packing, 512 KiB buffered I/O, and persistent-pool multi-threaded frame decoding.
  - LPC-prewhitened cross-channel FIR/scale decorrelation and Covariance Cholesky IRLS-L1 PARCOR estimation.
- **Tooling, verification, and repository infrastructure**:
  - Single source of truth for version (`include/takx/version.hpp`) shared across CMake and CLI.
  - Cross-platform Python test runner (`tests/run_all.py`) with standardized per-suite check counts and full CTest registration.
  - Reproducible benchmark script (`tools/benchmark.py`) supporting arbitrary WAV directories, long-file decode timing, and deterministic `--extended` high-resolution benchmarks.
  - C++20 library consumer example (`examples/library_example.cpp`) compiled and executed by CTest/CI.
  - Tag-triggered release workflow (`.github/workflows/release.yml`), `SECURITY.md`, `CONTRIBUTING.md`, issue/PR templates, `.clang-format`, and `.editorconfig`.

### Fixed
- Replaced GCC-only `__builtin_ctz`/`__builtin_clz` in `include/tak_decoder/simd_dot.hpp` with C++20 `<bit>` (`std::countr_zero` / `std::countl_zero`) so Windows x64 and x86 MSVC builds compile cleanly.
- Added runtime `cpu_supports_sse2()` dispatch and `__attribute__((target("sse2")))` on SSE2 helpers (with scalar fallback) plus 32-bit x86 fallbacks for `_mm_cvtsi128_si64` / `_mm_extract_epi64` in `src/takx/takx_predictor.cpp`, fixing Linux x86 32-bit (`-m32`) and Windows x86 builds.
- Eliminated remaining compiler and linker warnings across MSVC `/W4`, GCC (`-Warray-bounds`), ARM64 (`-Wunused-function`/`-Wunused-variable`), and macOS (`ld` duplicate static library warning).
- Fixed `docs/TAKX_FORMAT.md` container header field offsets, flag bit masks, and chunk type IDs to match `src/takx/takx_codec.cpp`.
- Fixed Windows Store `python3` alias detection in `tests/run_all.sh` and `tests/takdecomp_matrix.sh`.
- Decoupled `include/takx/takx_rans.hpp` from `include/tak_decoder/bitstream.hpp`.

## [2.0.0] - 2026-12-03

> Note: `v2.1.0` was the first annotated git tag in this repository; `2.0.0` corresponds to the initial public commit (`3a662e8`) and has no `v2.0.0` git tag.

### Added
- Initial public release of TAK-X (`TKX2` / `TKXC`) lossless and psychoacoustic hybrid codec (`Int8/16/24/32`, `Float32/64`, `1..32` ch, `1..768` kHz, RF64 archival, 64-bit `SeekTable`, `TagMeta`).
- Enhanced TAK 2.3.3 compatibility encoder and decoder derived from `Snesnopic/takdecomp` and FFmpeg's TAK decoder.
- Multi-format CLI transcoder (`takc`) with built-in C++20 FLAC, QOA, G.711, ADPCM, WAV/RF64/Wave64/AIFF/AIFC/CAF/AU/Raw codecs plus optional FFmpeg subprocess bridge.
- GitHub Actions CI matrix, ASan + UBSan hostile fuzzing suite, and Reference `Takc.exe` cross-check workflow.

[Unreleased]: https://github.com/mkduncan/TAKX-Audio-Codec/compare/v2.1.1...HEAD
[2.1.1]: https://github.com/mkduncan/TAKX-Audio-Codec/compare/v2.1.0...v2.1.1
[2.1.0]: https://github.com/mkduncan/TAKX-Audio-Codec/compare/3a662e8...v2.1.0
[2.0.0]: https://github.com/mkduncan/TAKX-Audio-Codec/commit/3a662e8
