# Contributing to TAKX Audio Codec

Thank you for your interest in contributing to **TAKX Audio Codec**.

## Core Engineering Requirements

1. **Bit-exactness is non-negotiable.** Any change touching predictors, entropy coding, decorrelation, SIMD kernels, container I/O, or sample conversion must preserve bit-identical decoded output. Run the full verification suite after every such change.
2. **Zero external compile-time dependencies.** The project builds with only a C++20 compiler, standard library, and `Threads`. Do not add third-party build dependencies.
3. **Preserve the license layout.** Every source file carries an `SPDX-License-Identifier` header (`MIT` or `LGPL-2.1-or-later`). Never strip SPDX headers or relabel LGPL-2.1-or-later files derived from `Snesnopic/takdecomp` or FFmpeg.
4. **Keep documentation synchronized with code.** Never estimate benchmark or test counts; run `tools/benchmark.py` and the test suites and paste measured output.
5. **Do not weaken tests or CI.** Fix root causes rather than skipping tests or removing CI jobs.
6. **Public benchmark drift gate.** Pull requests touching `CMakeLists.txt`, `include/{takx,tak_encoder,tak_decoder,tak_io}/**`, `src/{takx,tak_compat,io,cli}/**`, `tools/bench_public.py`, `tools/ci_apt_install.sh`, `tools/public_corpus.json`, `tools/public_corpus_v2.json`, `docs/assets/benchmark_public.json`, `docs/assets/benchmark_public_v2.json`, or `.github/workflows/bench.yml` run `.github/workflows/bench.yml`, which fails if fresh output drifts from `docs/assets/benchmark_public.json` (v1) or `docs/assets/benchmark_public_v2.json` (v2). Any PR that intentionally changes compressed sizes or encoder work must commit the updated JSONs, update `README.md` via `python3 tools/bench_public.py --update-readme docs/assets/benchmark_public.json README.md` and `python3 tools/bench_public.py --update-readme-v2 docs/assets/benchmark_public_v2.json README.md`, and include a before-and-after comparison line in the PR description.

## Building Locally

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
```

Sanitizer build (Clang/GCC):

```sh
cmake -B build_san -DCMAKE_BUILD_TYPE=Debug -DENABLE_SANITIZERS=ON
cmake --build build_san --parallel
```

## Running Verification

Run CTest (all registered local suites, including the C++20 library consumer example):

```sh
ctest --test-dir build -C Release --output-on-failure
```

Or run the cross-platform Python runner (Windows, Linux, macOS):

```sh
python tests/run_all.py
```

Or POSIX shell runner:

```sh
sh tests/run_all.sh
```

Run the ASan + UBSan fuzzing suite on a sanitizer build:

```sh
python tests/test_sanitizers.py build_san/bin/takc
```

If you have Thomas Becker's `Takc.exe` available locally (never commit proprietary binaries), point `TAKC_EXE` to it so the reference compatibility suites (`test_decoder_matrix.py`, `test_encoder_matrix.py`, `takdecomp_matrix.sh`) also run.

## Code Style & Formatting

- C++20 (`CMAKE_CXX_STANDARD 20`, no compiler extensions).
- Compiles with zero warnings under `-DTAKX_WERROR=ON` (`-Wall -Wextra -Wpedantic -Werror` on Clang/GCC/AppleClang and `/W4 /WX` on MSVC), verified across all 7 targets in `.github/workflows/ci.yml`.
- Formatting rules are defined in `.clang-format` and `.editorconfig` (4-space indentation, LF line endings, 120-column soft limit), verified in CI with pinned `clang-format`. For clean `git blame` history past the repository formatting commit, configure `git config blame.ignoreRevsFile .git-blame-ignore-revs`.
- Static analysis rules live in `.clang-tidy` (enforced in CI with `--warnings-as-errors='*'`).
- Run `python tools/check_docs.py` after updating documentation, benchmarks, charts, or fixtures to confirm zero drift.
- Keep pull requests focused with small, clear commits.
