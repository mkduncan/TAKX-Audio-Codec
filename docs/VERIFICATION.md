# TAKX Audio Codec — Local Verification Record

This document records every local build, test, sanitizer, static-analysis, coverage, revert-check, and baseline-comparison run executed on clean, committed trees while GitHub Actions CI/CD is disabled (`"enabled": false`).

Every run entry below records: exact commit SHA, exact command, toolchain and version, host machine, date, duration, exact pass/fail/skip counts (naming any failure), and the ignored log file path under `build/verification_logs/`.

---

## Host Machine & Toolchains

- **Machine**: Honor MagicBook, Intel Core i5-1135G7 (4 cores / 8 logical CPUs, AVX2/FMA), Windows 10 x64 (`AMD64`).
  - *Machine safety note*: This laptop experienced three memory-manager bugchecks under full-core compression workloads on 2026-12-06. All heavy local builds and test runs cap parallelism (`--parallel 2`, `ProcessorAffinity = 0x0F`, ≤ 4 logical CPUs) and write full logs to `build/verification_logs/`. Any timing figures measured on this laptop are provisional.
- **Clang**: `clang version 23.1.6` (`x86_64-pc-windows-msvc`, `C:\Program Files\LLVM\bin\clang++.exe`), with `clang-tidy` / `llvm-cov` / `llvm-profdata` (`LLVM version 23.1.6`) and ASan + UBSan runtime.
- **MSVC**: Visual Studio Community 18 (`18.11.4`, `x64` and 32-bit `Win32` toolsets).
- **CMake / Ninja**: `cmake version 4.4.4`, `ninja 1.13.2`.
- **Formatter**: Pinned `clang-format version 23.1.5`.
- **Python**: `Python 3.12.10` (`PATH`) and `Python 3.13` (resolved by CMake `FindPython3`).
- **External reference tools (local only, untracked)**: Reference `Takc.exe 2.3.3` (32-bit, SHA-256 `4c44f5c7901f2d98a5f7510a2ba99fc4bf2f17da68437a0b04f6792a6a2a0b52`), `ffmpeg version 9.0.2-full_build-www.gyan.dev`, Git Bash `sh.exe`.

---

## Owner decisions (delegated)

On 2026-12-07 the repository owner delegated all open owner decisions in this chat, instructing the agent to pick the recommended option for each, follow every rule in the programme (no weakened tests, floors, or specifications, and no claim without a recorded run), and record each choice and reason here:

1. **`v2.2.0` tag & release disposition — Option (b): leave `v2.2.0` untouched and unpublished; release `2.2.1` from `fix/2.2.1`.**
   - *Reason*: `v2.2.0` (`4d1a96f`) is already pushed and must never be moved, deleted, or re-created, has no recorded verification run, and ships stack use-after-scope UB (**N1**) on failure paths in `TakxCodec::decode_file`, `TakxCodec::encode_file`, and `takenc::Encoder::encode_file`. Leaving `v2.2.0` unpublished avoids shipping known UB and unverified binaries, while `2.2.1` fixes N1 and all remaining review defects with full recorded local verification before tagging and releasing.
2. **D3 (Legacy 64-tap NLMS energy `E`) — Option (a): keep exact 64-bit `E` normative across AVX2, scalar, and `docs/TAKX_FORMAT.md`, and explicitly document the `2.0.0` AVX2 compatibility break (keep format magic `TKX2`, no silent retry).**
   - *Reason*: Exact 64-bit energy accumulation matches the mathematical specification (`docs/TAKX_FORMAT.md` §3.5) and guarantees identical decoding across all architectures (AVX2, SSE2, ARM64, scalar). The current encoder has not emitted legacy NLMS since `2.0.0`, so keeping `TKX2` while explicitly documenting in `CHANGELOG.md` and `docs/TAKX_FORMAT.md` that saturated `2.0.0` AVX2 legacy-NLMS streams (32 regressors averaging > 11,585) decode differently and fail default MD5 verification keeps the format specification clean, deterministic, and transparent.
3. **D4 (`expand_parcor_levinson` overflow bound) — Option (b): raise `kLevinsonSafetyLimit` from $2^{44}$ to $2^{48}$ (`1LL << 48`).**
   - *Reason*: Releases `2.0.0`–`2.1.1` ran `int64_t` Levinson exact and UB-free for $|a| < 2^{48}$, and the `Int128` implementation is exact and UB-free up to $\sim 2^{62}$. Raising the rejection bound to $2^{48}$ (and updating `docs/TAKX_FORMAT.md`, `R8.60`, `tests/reference_decoder.py`, `CHANGELOG.md`, plus adding a KAT peaking in $(2^{44}, 2^{48}]$) eliminates the backward-compatibility break on $(2^{44}, 2^{48}]$ streams and avoids rejecting valid encoder candidates.
4. **D21 (MD5 verification rule, `.tak` vs `.takx`) — Option (a): keep `.tak -t` matching Reference `Takc.exe` (`-t` verifies CRC-24s; `-md5` adds PCM MD5 check) while `.takx` always verifies stored PCM MD5 on full `-d`/`-t` (non-`--seek`); remove dead `check_md5` parameter in `do_takx_decode`.**
   - *Reason*: Matches Thomas Becker's Reference `Takc.exe` CLI contract pinned in `tests/takdecomp_matrix.sh` for `.tak` while guaranteeing default end-to-end PCM integrity verification for `.takx`. Documented explicitly in `--help`, `README.md`, and `CHANGELOG.md` (removing the inaccurate "unified" claim).
5. **S2 (`WaveMeta` precedence when `.takxc` sidecar is attached) — Option (a): use `.takxc` `WaveMeta` when present, and fall back to main `.takx` `WaveMeta` when `.takxc` carries none.**
   - *Reason*: Matches `docs/TAKX_FORMAT.md` §2.3 as written and avoids discarding valid archival WAV metadata when an attached sidecar omits `WaveMeta`. Implemented consistently in both C++ (`src/takx/takx_decode.cpp`) and `tests/reference_decoder.py` with a guarding test.
6. **Direct push of `4d1a96f` to `main` & branch protection (`A3-08`) — Accept `4d1a96f` after the fact (fix forward from `fix/2.2.1`, never rewrite `main`); keep `main` unprotected while GitHub Actions is off and commit exact `gh api` protection commands in `docs/REPOSITORY_SETTINGS.md`.**
   - *Reason*: Rewriting `main` is forbidden, and branch protection requiring status checks is explicitly forbidden while Actions is disabled. Recording the ready-to-run `gh api` commands in `docs/REPOSITORY_SETTINGS.md` closes `A3-08` cleanly until CI resumes.
7. **Carryover `App1-A4` (SeekTable > 11,184,808 frames) — Keep omitting `SeekTable` and clearing `HasSeekTable` when frame count exceeds `11,184,808` (and clarify unseekable/stdout behavior in `D14`/`S10`).**
   - *Reason*: Preserves single-pass streaming and never emits a chunk exceeding the 64 MiB `SeekTable` decoder cap, while decoders still support full decode and linear-scan `--seek` fallback. Guarded by an `11,184,809`-entry cap test.
8. **Carryover fixture provenance & licensing (`App3-B7`, `App3-Misc-1`, `NOTICE`) — Keep MIT/LGPL boundary split (`simd_primitives.hpp`, `psycho.hpp`, `worker_pool.hpp`, `takx_psycho.cpp` MIT; `simd_dot.hpp` restored to LGPL-2.1-or-later), document honest provenance of `3a662e8` fixtures replaced by MIT synthetic WAVs in `5129c89`, record owner's prior confirmation of original harness scripts (`damage_tak.py`, `make_wavs.py`, `run_all.py`, `run_all.sh`, `strip_wave_data.py`, `takdecomp_matrix.sh`, `wav_compare.py`, `tools/trace_bits.py`), and fix verified first-commit hashes & FFmpeg `takdec.c` comparison notes in `NOTICE`.**
   - *Reason*: Ensures `takx_core` and `tak_io` remain strictly free of LGPL/FFmpeg code while eliminating every factual or overclaimed statement in `NOTICE`.

---

## Outward-Facing Permissions Recorded

| Date | Permission Granted by Owner | Scope & Conditions |
| :--- | :--- | :--- |
| 2026-12-07 | Mandatory ban on GitHub Actions / billed services | Never run, dispatch, re-run, schedule, or re-enable GitHub Actions or any paid GitHub service. Confirm `gh api repos/mkduncan/TAKX-Audio-Codec/actions/permissions` reports `"enabled": false` before every push, tag, or release. |
| 2026-12-07 | Conditional end-of-session merge, push, tag, release, and release-note edits | Owner gave explicit `yes` in chat for end-of-session: (1) merge `fix/2.2.1` into `main` (and close/merge open PRs) **only if** the full test suite passes on the exact merged commit and is recorded here (local evidence accepted in place of CI); (2) push `main` (fast-forward or merge commit) and delete only branches created and merged in this session; (3) create new tag `v2.2.1` and GitHub Release **only if** full suite passed & recorded on the tagged commit, clean-tree artefacts have recorded SHA-256s, and release notes contain only verified facts stating local build/test without CI (never move/delete/re-create existing tags, releases, or assets); (4) edit existing release notes (`v2.1.0`/`v2.1.1`) **only** to remove or correct claims flagged false by the review, listing every edit. Branch protection requiring status checks, force-push/history rewrite, and visibility changes remain forbidden. |

---

## Recorded Runs

*(Runs are appended chronologically below on clean, committed trees.)*
