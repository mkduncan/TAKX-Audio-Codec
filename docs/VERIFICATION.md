# TAKX Audio Codec — Local Verification Record

This document records every local build, test, sanitizer, static-analysis, coverage, revert-check, and baseline-comparison run executed on clean, committed trees while GitHub Actions CI/CD is disabled (`"enabled": false`).

Every run entry below records: exact commit SHA, exact command, toolchain and version, host machine, date, duration, exact pass/fail/skip counts (naming any failure), and the ignored log file path under `build/verification_logs/`.

---

## Host Machine & Toolchains

- **Machine**: Honor MagicBook, Intel Core i5-1135G7 (4 cores / 8 logical CPUs, AVX2/FMA), Windows 10 x64 (`AMD64`).
  - *Machine safety note*: This laptop experienced three memory-manager bugchecks under full-core compression workloads on 2026-12-06. All heavy local builds and test runs cap parallelism (`--parallel 2` / `ProcessorAffinity = 0x0F`, ≤ 4 logical CPUs) and write full logs to `build/verification_logs/`. Any timing figures measured on this laptop are provisional.
- **Clang**: `clang version 23.1.6` (`x86_64-pc-windows-msvc`, `C:\Program Files\LLVM\bin\clang++.exe`), with `clang-tidy 23.1.6`, `llvm-cov 23.1.6`, `llvm-profdata 23.1.6`, ASan + UBSan runtime.
- **MSVC**: Visual Studio Community 2026 (`18.11.12402.416`, x64 and Win32 32-bit toolsets).
- **CMake / Ninja**: `cmake 4.4.4`, `ninja`.
- **Formatter**: Pinned `clang-format 23.1.5`.
- **Python**: `Python 3.12.10` / `Python 3.13` (CTest).
- **External reference tools (local only, untracked)**: Reference `Takc.exe` 2.3.3 (32-bit, SHA-256 `4c44f5c7901f2d98a5f7510a2ba99fc4bf2f17da68437a0b04f6792a6a2a0b52`), `FFmpeg 9.0.2` (`gyan.dev`), Git Bash `sh.exe`.

---

## Owner Decisions & Outward-Facing Permissions

| Date | Topic | Decision / Permission Recorded |
| :--- | :--- | :--- |
| 2026-12-07 | GitHub Actions / billed services | **Mandatory ban**: GitHub Actions must stay disabled (`"enabled": false`); zero billed GitHub services may be triggered until explicitly lifted in chat by the owner. |
| 2026-12-07 | Tag `v2.2.0` (`4d1a96f`) | **Never move, delete, or re-create `v2.2.0`.** Per owner delegation ("Follow your own best recommendations for all decisions"), leave `v2.2.0` unpublished and target **`2.2.1`** from branch `fix/2.2.1` after fixing N1 and all remaining review-2 defects. |
| 2026-12-07 | D3 (Legacy 64-tap NLMS `E`) | Owner delegated best recommendation: keep exact 64-bit `E` normative across AVX2, scalar, and `docs/TAKX_FORMAT.md`, and explicitly document the `2.0.0` AVX2 saturated-regressor compatibility caveat in `CHANGELOG.md` and `docs/TAKX_FORMAT.md` (keeping `TKX2`, as the current encoder never emits legacy NLMS). |
| 2026-12-07 | D4 (`expand_parcor_levinson` bound) | Owner delegated best recommendation: raise `kLevinsonSafetyLimit` from $2^{44}$ to $2^{48}$ (`1LL << 48`), preserving full compatibility with all streams `2.0`–`2.1.1` decoded deterministically while remaining UB-free in `Int128` (exact to $\sim 2^{62}$). Update `docs/TAKX_FORMAT.md`, `R8.60`, and `CHANGELOG.md`, and add a known-answer test with intermediates in $(2^{44}, 2^{48}]$. |
| 2026-12-07 | D21 (MD5 verification rule) | Owner delegated best recommendation: keep `.tak -t` matching Reference `Takc.exe` (`-md5` adds PCM MD5 check) while `.takx` always verifies stored PCM MD5 on full `-d`/`-t`; remove dead `check_md5` parameter in `do_takx_decode` and state format-specific rules accurately across `--help`, `README.md`, and `CHANGELOG.md`. |
| 2026-12-07 | S2 (`.takxc` `WaveMeta` precedence) | Owner delegated best recommendation: match `docs/TAKX_FORMAT.md` §2.3 — use `.takxc` `WaveMeta` when present, and fall back to main `.takx` `WaveMeta` when `.takxc` carries none (both C++ decoder and `tests/reference_decoder.py`). |
| 2026-12-07 | `4d1a96f` on `main` & branch protection (`A3-08`) | Owner delegated best recommendation: accept `4d1a96f` on `main` after the fact (fix forward from `fix/2.2.1`, never rewrite `main`); keep branch protection off while Actions is disabled and commit the exact `gh api` commands in `docs/REPOSITORY_SETTINGS.md`. |
| 2026-12-07 | Carryover `App1-A4` (SeekTable > 11,184,808) | Owner delegated best recommendation: omit SeekTable and clear `HasSeekTable` when frame count exceeds `11,184,808` (and clarify unseekable/stdout semantics in `D14`/`S10`). |
| 2026-12-07 | Carryover fixture provenance & licensing (`NOTICE`) | Owner previously confirmed in session that the 7 original harness scripts (`damage_tak.py`, `make_wavs.py`, `run_all.py`, `run_all.sh`, `strip_wave_data.py`, `takdecomp_matrix.sh`, `wav_compare.py`, plus `tools/trace_bits.py`) were authored/owned by `mkduncan`, and delegated the MIT/LGPL boundary split (`simd_primitives.hpp`, `psycho.hpp`, `worker_pool.hpp`, `takx_psycho.cpp` MIT; `simd_dot.hpp` restored to LGPL-2.1-or-later). `NOTICE` updated with verified first-commit hashes and side-by-side comparison notes. |
| 2026-12-07 | End-of-session merge/push/tag | Owner authorized in chat: *"At the end, commit and push to the main branch, after merging all other branches, closing and merging PRs, and tags, etc."* — to be executed only after full recorded local verification passes on the final commit of `fix/2.2.1` and `gh api repos/mkduncan/TAKX-Audio-Codec/actions/permissions` confirms `"enabled": false`. |

---

## Recorded Runs

*(Runs are appended chronologically below on clean, committed trees.)*
