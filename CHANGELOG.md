# Changelog

All notable changes to **TAKX Audio Codec** are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and
version numbers correspond to `include/takx/version.hpp` and `CMakeLists.txt`.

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

### Added
- Initial public release of TAK-X (`TKX2` / `TKXC`) lossless and psychoacoustic hybrid codec (`Int8/16/24/32`, `Float32/64`, `1..32` ch, `1..768` kHz, RF64 archival, 64-bit `SeekTable`, `TagMeta`).
- Enhanced TAK 2.3.3 compatibility encoder and decoder derived from `Snesnopic/takdecomp` and FFmpeg's TAK decoder.
- Multi-format CLI transcoder (`takc`) with built-in C++20 FLAC, QOA, G.711, ADPCM, WAV/RF64/Wave64/AIFF/AIFC/CAF/AU/Raw codecs plus optional FFmpeg subprocess bridge.
- GitHub Actions CI matrix, ASan + UBSan hostile fuzzing suite, and Reference `Takc.exe` cross-check workflow.
