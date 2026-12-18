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
- **External reference tools (local only, untracked)**: Reference `Takc.exe 2.3.3` (32-bit, SHA-256 `a78a96a6fb7c0a83dfa6d2ed9156f11a51a5f1deed97187c18b24def82dbc195`), `ffmpeg version 9.0.2-full_build-www.gyan.dev`, Git Bash `sh.exe`.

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
9. **2.3.0 deterministic tie-break on `44100_2ch_24b_long.wav -p4m` — Keep `std::stable_sort` with ascending tap-index tie-breaking in `polish_parcor_codes` (`src/takx/takx_lpc.cpp:1416`) and explain the single `+839` B (`+2.78%` compressed / `+0.063 pp` PCM) delta in `CHANGELOG.md`.**
   - *Reason*: Avoids overfitting deterministic C++ tie-breaking to MSVC's unstable `std::sort` permutation; `145/150` `(file x preset)` comparisons match `+0` B, `4/150` improve (`-1` to `-8` B), `SIMD == scalar` has `0` mismatches, and `44100_2ch_24b_long.wav -p4m` differs only by 2 LSBs in Frame 2 tail PARCOR codes on a synthetic 5 s sine wave (`2.28% -> 2.34%` of PCM).
10. **Drop `OptimFROG 5.100` from automated `bench.yml` fetches (recorded in `tools/public_corpus.json` `dropped_tools`).**
    - *Reason*: `losslessaudio.org/License.php` explicitly states `"Please do not directly link to the Release Packages on the OptimFROG website, but instead link to the main OptimFROG download page"`, and automated GitHub-hosted runner fetches returned a `7,298`-byte non-archive response in CI run `48754039459`. Optional `--ofr` support remains in `tools/bench_public.py` for manual local runs.
11. **`2026-12-18` brief reconciliation against live GitHub state and repository data (`2.7.0`/`2.8.0` programme).**
    - *Scheduled fuzz run*: The `2026-12-13` brief snapshot (`18:35 UTC`) preceded `Scheduled libFuzzer Fuzzing` run `49147996280` (`schedule` event, `2026-12-13T18:37:41Z` on `7544181`, `4/4` PASS) by two minutes. Per the standing rule ("Where they differ, GitHub is right"), Item 2 records that `schedule`-event run rather than dispatching a redundant manual run.
    - *Dependabot PRs #28 and #29*: Opened `2026-12-13T23:22 UTC` after the brief snapshot; each failed CodeQL (`49178308720`, `49178315813`) due to bumping only one of `github/codeql-action/{init,analyze}` from `4.39.5` to `4.39.6`. Combined in PR #36 along with a `codeql-action` group in `.github/dependabot.yml`, and closed #28/#29 citing PR #36.
    - *`v2.6.0` best-preset grown tracks vs `v2.5.1`*: The brief cited 4 tracks (`03`, `13`, `15`, `19`). Checking `f272d34:docs/assets/benchmark_public_v2.json` against `docs/assets/benchmark_public_v2.json` confirms 9 tracks total where `min(-p0..-p4m)` grew in `2.6.0` (all at `-p4m`): the 7 `-p4m`-grown tracks (`02` `+178`, `03` `+1,340`, `06` `+745`, `07` `+1,845`, `12` `+280`, `13` `+1`, `14` `+134` B) plus `15_proverbs2_speech_24b_44k` (`+1,124` B vs `2.5.1 -p3`) and `19_amsterdam_tram_float32_48k` (`+5,106` B vs `2.5.1 -p4`). The dated `v2.6.0` release-note correction and `CHANGELOG.md` report all 9 accurately while naming `03`, `13`, `15`, and `19` explicitly.

---

## Outward-Facing Permissions Recorded

| Date | Permission Granted by Owner | Scope & Conditions |
| :--- | :--- | :--- |
| 2026-12-07 | Mandatory ban on GitHub Actions / billed services | Never run, dispatch, re-run, schedule, or re-enable GitHub Actions or any paid GitHub service. Confirm `gh api repos/mkduncan/TAKX-Audio-Codec/actions/permissions` reports `"enabled": false` before every push, tag, or release. |
| 2026-12-07 | Conditional end-of-session merge, push, tag, release, and release-note edits | Owner gave explicit `yes` in chat for end-of-session: (1) merge `fix/2.2.1` into `main` (and close/merge open PRs) **only if** the full test suite passes on the exact merged commit and is recorded here (local evidence accepted in place of CI); (2) push `main` (fast-forward or merge commit) and delete only branches created and merged in this session; (3) create new tag `v2.2.1` and GitHub Release **only if** full suite passed & recorded on the tagged commit, clean-tree artefacts have recorded SHA-256s, and release notes contain only verified facts stating local build/test without CI (never move/delete/re-create existing tags, releases, or assets); (4) edit existing release notes (`v2.1.0`/`v2.1.1`) **only** to remove or correct claims flagged false by the review, listing every edit. Branch protection requiring status checks, force-push/history rewrite, and visibility changes remain forbidden. |
| 2026-12-08 | GitHub Actions re-enabled (standard free GitHub-hosted runners only) + branch `fix/2.2.1-followup` | Owner lifted the no-Actions rule for `mkduncan/TAKX-Audio-Codec` (public repo; standard free runners only: `ubuntu-24.04`, `ubuntu-24.04-arm`, `macos-15`, `windows-2022`; never larger/self-hosted runners, Codespaces, Git LFS, or paid Packages). Authorized `gh api -X PUT repos/mkduncan/TAKX-Audio-Codec/actions/permissions -F enabled=true` (confirmed `{"enabled":true,"allowed_actions":"all","sha_pinning_required":false}`), pushing `fix/2.2.1-followup`, and dispatching/re-running workflows on it. Owner delegated design/plan decisions (1a: prove MSVC via CI & clarify Run 8; 2a: plan branch protection on `main` + `has_projects=false` after green CI; 3a: plan `v2.2.2` release via `release.yml` for all 6 platforms); separate explicit `yes` still required before any merge/push to `main`, tag, release, release-note edit, or repo-settings change other than enabling Actions. |
| 2026-12-08 | PR #3 merge, `v2.2.2` release, `main` branch protection, `has_projects=false`, and `v2.2.1` note edit | Owner approved all four outward-facing actions in chat (`"I approve of all outward facing options."`). PR #3 merged `fix/2.2.1-followup` (`4ddb82d`) into `main` (`74cd7aa`); `v2.2.2` tagged on `74cd7aa` after 21/21 push CI green and published via release run `48201715919`; `has_projects=false` and `main` branch protection (21 contexts) applied; `v2.2.1` release note corrected inline for `"10/10 logged local CTest suites"`. |
| 2026-12-10 | Standing pre-authorization for `2.3.0` work branches, PR merges, and `release.yml` release | Owner brief (`01-takx-audio-codec.md`) pre-authorizes enabling Dependabot security updates (`automated-security-fixes`), pushing work branches, opening/merging green PRs to `main`, tagging/publishing `v2.3.0` via `release.yml` once release gates pass, and running manual `fuzz.yml` on `main` if no scheduled run exists. |

---

## CI Verification Ledger (2.2.2+)

| Date | Commit | Workflow & Run URL | Jobs Passed / Total | Key Counts |
| :--- | :--- | :--- | ---: | :--- |
| 2026-12-08 | `4ddb82d` | `Build & Test` ([48194591286](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48194591286)), `Ref Compat` ([48194595831](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48194595831)), `CodeQL` ([48194600156](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48194600156)) | `21/21` | 7 targets `18/18`, ASan+UBSan `7/7`, Wine `810/270/48/69` |
| 2026-12-08 | `74cd7aa` | `Build & Test` ([48198652189](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48198652189)), `Ref Compat` ([48198652167](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48198652167)), `CodeQL` ([48198652182](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48198652182)) | `21/21` | 7 targets `18/18`, ASan+UBSan `7/7`, Wine `810/270/48/69`, cov `89.58%` / `94.88%` / `87.26%` / `77.93%` |
| 2026-12-09 | `74cd7aa` (`v2.2.2`) | `Release` ([48201715919](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48201715919)) | `8/8` | 6 archives + `SHA256SUMS.txt` (digests match GitHub) + SLSA attestations |
| 2026-12-10 | `4e48b8d` (`PR #4`) | `Build & Test` ([48488458760](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48488458760)), `Ref Compat` ([48488458833](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48488458833)), `CodeQL` ([48488458780](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48488458780)) | `21/21` | All 7 targets `stream_hash_manifest` `94/94` (0 overrides), `44/44` unit, ASan+UBSan `7/7` |
| 2026-12-10 | `8b82674` | `Build & Test` ([48492281050](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48492281050)), `Ref Compat` ([48492281103](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48492281103)), `CodeQL` ([48492281087](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48492281087)) | `21/21` | 7 targets `18/18` (`94/94` hashes, 0 overrides), cov `89.47%` / `94.82%` / `87.15%` / `77.75%` (`58` files) |
| 2026-12-10 | `8b82674` | `libFuzzer` `manual` ([48494496891](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48494496891)) | `4/4` | `fuzz_takx`: `307,800` (121s, 0 crashes); `fuzz_takxc`: `107,284` (121s, 0); `fuzz_tak`: `151,607` (121s, 0); `fuzz_io`: `749,360` (121s, 0) |
| 2026-12-10 | `92b11c9` (local) | `v2.2.2` vs `2.3.0` size check (`syn18` + `conf21`) | `39/39` | `SIMD==scalar` `0` diffs; `syn18`: `p0=500,959`, `p1=267,576`, `p2=262,629`, `p3=216,012 (-8)`, `p4=225,891 (-1)`, `p4m=179,624 (+839 on 24b_long)`; `conf21`: `p2=176,945`, `p4m=173,607 (-8)` |
| 2026-12-10 | `c3bdebe` (`PR #5`) | `Build & Test` ([48495117404](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48495117404)), `Ref Compat` ([48495117279](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48495117279)), `CodeQL` ([48495117415](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48495117415)) | `21/21` | `2.3.0` version/CHANGELOG/README/coverage/fuzz prep |
| 2026-12-10 | `b324b05` | `Build & Test` ([48497431567](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48497431567)), `Ref Compat` ([48497431475](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48497431475)), `CodeQL` ([48497431465](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48497431465)) | `21/21` | Tagged `v2.3.0`: 7 targets `18/18` (`94/94` hashes, 0 overrides), cov `89.45%` / `94.82%` / `87.16%` / `77.81%` (`58` files) |
| 2026-12-10 | `b324b05` (`v2.3.0`) | `Release` ([48501684403](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48501684403)) | `8/8` | 6 archives + `SHA256SUMS.txt` (all 6 GitHub digests verified) + SLSA attestations |
| 2026-12-11 | `c5070ef` (`PR #7`) | `Build & Test` ([48730846091](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48730846091)), `Ref Compat` ([48730846063](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48730846063)), `CodeQL` ([48730846185](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48730846185)) | `21/21` | `docs/CONFORMANCE.md` `2.3.0` ledger update (`V230-01`–`V230-04`) |
| 2026-12-11 | `77818d3` (`PR #8`) | `Build & Test` ([48737845953](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48737845953)), `Ref Compat` ([48737845952](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48737845952)), `CodeQL` ([48737846019](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48737846019)) | `21/21` | NEON decode kernels: 7 targets `18/18` (`94/94` hashes, `0` overrides), `ubuntu-24.04-arm` & `macos-15` `TAKX_DISABLE_SIMD=1` parity PASS (`611/611` + `78/78`), `ubuntu-24.04-arm` median-of-5 decode `3.02x` s16 (`342.15 -> 113.40 ms`) / `2.64x` s24 (`183.33 -> 69.35 ms`) bit-exact, cov `89.60%` / `95.06%` / `87.31%` / `77.87%` |
| 2026-12-11 | `dcdb0a9` (`v2.4.0` tag) | `Build & Test` ([48745916637](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48745916637)), `Ref Compat` ([48745916499](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48745916499)), `CodeQL` ([48745916519](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48745916519)) | `21/21` | Tagged `v2.4.0`: 7 targets `18/18` (`94/94` hashes, `0` overrides), ARM64 NEON parity PASS, `ubuntu-24.04-arm` median-of-5 decode `2.37x` s16 (`262.36 -> 110.61 ms`) / `2.14x` s24 (`142.36 -> 66.55 ms`) bit-exact |
| 2026-12-11 | `dcdb0a9` (`v2.4.0`) | `Release` ([48750733548](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48750733548)) | `8/8` | 6 archives + `SHA256SUMS.txt` (all 6 GitHub digests verified, 0 mismatches) + SLSA attestations |
| 2026-12-11 | `43f5612` (`PR #9`) | `Build & Test` ([48750863982](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48750863982)), `Ref Compat` ([48750864202](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48750864202)), `CodeQL` ([48750863981](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48750863981)) | `21/21` | Public CI benchmark workflow (`bench.yml`, `tools/public_corpus.json`, `tools/bench_public.py`) |
| 2026-12-11 | `f13c6e7` (`PR #9` merge) | `Public Corpus Benchmark` ([48754039459](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48754039459)) | `0/1` | **FAIL**: OptimFROG direct fetch returned 7,298 B non-archive response |
| 2026-12-11 | `c6e003a` (`PR #11`) | `Build & Test` ([48772335812](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48772335812)), `Ref Compat` ([48772335743](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48772335743)), `CodeQL` ([48772335720](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48772335720)) | `21/21` | Dropped OptimFROG per license; added `wine64` HALAC support |
| 2026-12-11 | `c6e003a` | `Public Corpus Benchmark` ([48772347894](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48772347894)), `Public Corpus Benchmark` ([48778902320](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48778902320)) | `1/1`, `0/1` | `48772347894` (`2.4.0` full baseline, `-p2` `22,742,640` B, archived in `docs/assets/experiments/bench_240_full_48772347894.json`); `48778902320` **CANCELLED** |
| 2026-12-11 | `bf652c7` (`PR #10`) | `Build & Test` ([48779275430](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48779275430)), `Ref Compat` ([48779275327](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48779275327)), `CodeQL` ([48779275473](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48779275473)) | `21/21` | `takc --recover`: exit code `2`, silence-replacement, byte-flip `test_takx` & corpus seed replay |
| 2026-12-11 | `8d09cef` (`PR #12`) | `Build & Test` ([48787417184](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48787417184)), `Ref Compat` ([48787417163](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48787417163)), `CodeQL` ([48787417220](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48787417220)) | `21/21` | Pinned `wavpack --no-threads` for deterministic `-hhx4` benchmark output |
| 2026-12-11 | `7aa4e07` | `Public Corpus Benchmark` ([48778906455](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48778906455)) | `1/1` | Pre-Item-5/6 `2.4.0` baseline: `-p3` `22,648,461` B (`2,421.57B` MACs); `-p4m` `22,553,853` B (`10,858.03B` MACs); archived `docs/assets/experiments/bench_240_work_baseline_48778906455.json` |
| 2026-12-11 | `8851ba3` | `Public Corpus Benchmark` ([48778914257](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48778914257)) | `1/1` | Item 6 (`feat/long-to-short-nlms`): `-p3` `22,573,267` B (`-0.3320%`); `-p4m` `22,527,396` B (`-0.1173%`); archived `docs/assets/experiments/bench_item6_long_short_48778914257.json` |
| 2026-12-11 | `5a6b9a8` | `Public Corpus Benchmark` ([48797213792](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48797213792)) | `1/1` | Item 5 (`feat/cheaper-encoder-search`): `-p3` `22,651,771` B (`+0.0146%`, `3.179x` MACs); `-p4m` `22,557,640` B (`+0.0168%`, `3.674x` MACs); archived `docs/assets/experiments/bench_item5_v16_48797213792.json` |
| 2026-12-11 | `b54e4fc` | `Public Corpus Benchmark` ([48759315790](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48759315790)) | `1/1` | Item 9 format 2.2 oracles (`9.1`–`9.5`): all negative (`<= 0.0907%`, below `0.2%`–`0.5%` thresholds); archived `docs/assets/experiments/oracle_v22_report_48759315790.json` |
| 2026-12-11 | `d8968d7` | `Public Corpus Benchmark` ([48799664249](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48799664249), [48799690000](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48799690000)) | `2/2` | Combined `2.5.0` (`-p4m` `22,532,516` B / `44.26%` PCM): 2x runs byte-identical SHA-256 `9a49327d...` |
| 2026-12-11 | `2bc0aa6` (`PR #13`) | `Build & Test` ([48808196229](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48808196229)), `Ref Compat` ([48808196359](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48808196359)), `CodeQL` ([48808196246](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48808196246)) | `21/21` | Items 5+6 + single `stream_hashes.json` regen (`94/94`, `0` overrides, `50/50` unit); att1 failed on `macOS ARM64` (cancelled, no runner) & `Shard 1/3` (`150064237863` cancelled at 25m after `Install dependencies` stalled `1,136 s` in `apt-get`, leaving `301 s` for Wine); passed on 1 `--failed` rerun |
| 2026-12-11 | `3028380` (`PR #13` merge) | `Build & Test` ([48818557975](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48818557975)), `Ref Compat` ([48818557982](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48818557982)), `CodeQL` ([48818558142](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48818558142)) | `19/21` | **FAIL (never re-run on `main`):** `48818557975` `15/16` (`macOS ARM64` cancelled — no runner); `48818557982` `3/4` (`Shard 1/3` `Install dependencies` `apt-get` exit `100`); `CodeQL` `1/1` |
| 2026-12-11 | `f1bddb9` (`PR #14`) | `Build & Test` ([48819135085](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48819135085)), `Ref Compat` ([48819134383](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48819134383)), `CodeQL` ([48819135899](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48819135899)) | `21/21` | `2.5.0` docs/version/README public benchmark & `check_public_benchmark` drift gate (`Library Consumer (FetchContent - macOS ARM64)` passed on 1 `--failed` infra rerun after transient cancellation) |
| 2026-12-11 | `838d64b` (`PR #14`) | `Build & Test` ([48823874629](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48823874629)), `Ref Compat` ([48823874688](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48823874688)), `CodeQL` ([48823874792](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48823874792)) | `20/21` | `48823874629` `12/16` -> `16/16` on 1 `--failed` rerun (`Clang` `apt` `403`, `GCC` cancelled at 30m after `1,570 s` in `apt`, 2x `macOS` no runner); `48823874688` **FAIL** `3/4` both attempts (`Shard 1/3` att1 cancelled at 25m after `938 s` in `apt`; att2 `packages.microsoft.com` `403` exit `100`) |
| 2026-12-11 | `0ef833c` (`PR #14`) | `Build & Test` ([48832195359](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48832195359)), `Ref Compat` ([48832195251](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48832195251)), `CodeQL` ([48832195253](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48832195253)) | `21/21` | Workflow `apt` source cleanup & Wine/build timeouts (`0` reruns) |
| 2026-12-11 | `2b618dd` (`v2.5.0` tag) | `Build & Test` ([48835022299](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48835022299)), `Ref Compat` ([48835022293](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48835022293)), `CodeQL` ([48835022301](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48835022301)) | `21/21` | Release-gate `main` push CI on `2b618dd` (`0` reruns; 7 targets `18/18`, `94/94` hashes, `0` overrides; cov `90.17%` / `95.32%` / `87.63%` / `78.28%`; ARM64 decode `2.40x` s16 / `2.17x` s24; `Shard 2/3` spent `1,562 s` of `37 m` in `apt`) |
| 2026-12-11 | `2b618dd` (`v2.5.0`) | `Public Corpus Benchmark` ([48835032351](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48835032351), [48842162762](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48842162762)) | `2/2` | Both `main` & `v2.5.0` tag runs byte-identical JSON SHA-256 `9a49327d...` (matching `docs/assets/benchmark_public.json`) |
| 2026-12-11 | `2b618dd` (`v2.5.0`) | `Release` ([48842162557](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48842162557)) | `8/8` | 6 archives + `SHA256SUMS.txt` (all 6 GitHub digests verified, `0` mismatches) + SLSA attestations |
| 2026-12-11 | `7d5e509` (`PR #15`) | `Build & Test` ([48845645162](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48845645162)), `Ref Compat` ([48845644939](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48845644939)), `CodeQL` ([48845644943](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48845644943)) | `21/21` | Recorded `v2.5.0` release verification ledger (`V250-05`) |
| 2026-12-11 | `a44e690` (`PR #15` merge) | `Build & Test` ([48850878861](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48850878861)), `Ref Compat` ([48850878972](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48850878972)), `CodeQL` ([48850878934](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48850878934)) | `21/21` | `main` push CI on PR #15 merge (`0` reruns) |
| 2026-12-11 | `2a4ecfc` (`PR #16`) | `Build & Test` ([48882316704](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48882316704)), `Ref Compat` ([48882316697](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48882316697)), `CodeQL` ([48882316719](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48882316719)) | `21/21` | Corrected 2.4.0/2.5.0 records, coverage summary, failed CI ledger rows, and archived 5 experiment JSONs (`0` reruns) |
| 2026-12-11 | `a44e690` (`main`) | `Scheduled libFuzzer Fuzzing` ([48882358202](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48882358202)) | `4/4` | `1,834,874` runs in `120 s`/target, `0` crashes (`fuzz_takx_decode` `160,736` / `cov: 6858`, `fuzz_takxc_decode` `174,939`, `fuzz_tak_decode` `89,648`, `fuzz_io_containers` `1,409,551`; pre-`llvm-cov` recovery-branch verification) |
| 2026-12-11 | `dd775b7` (`PR #16` merge) | `Build & Test` ([48888919386](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48888919386)), `Ref Compat` ([48888919347](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48888919347)), `CodeQL` ([48888919252](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48888919252)) | `21/21` | `main` push CI on PR #16 merge (`0` reruns) |
| 2026-12-11 | `2ee7be4` (`PR #17`) | `Build & Test` ([48889179863](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48889179863)), `Ref Compat` ([48889179794](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48889179794)), `CodeQL` ([48889179932](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48889179932)), `fuzz.yml` ([48889176935](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48889176935)) | `25/25` | `fuzz.yml` `llvm-cov` recovery gate (`429,663` runs in `30 s`/target, `0` crashes; `llvm-cov` hits `806`/`4`/`45`/`3`; `0` reruns) |
| 2026-12-11 | `0637fe2` (`PR #17` merge) | `Build & Test` ([48894514570](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48894514570)), `Ref Compat` ([48894514620](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48894514620)), `CodeQL` ([48894514576](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48894514576)) | `21/21` | `main` push CI on PR #17 merge (`0` reruns) |
| 2026-12-11 | `0637fe2` (`main`) | `Scheduled libFuzzer Fuzzing` ([48894522336](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48894522336)) | `4/4` | `1,905,830` runs in `120 s`/target, `0` crashes (`fuzz_takx_decode` `195,689` / `cov: 7000`, `llvm-cov` recovery hits `1.76k`/`14`/`65`/`4`; `takxc` `163,008`, `tak` `112,797`, `io` `1,434,336`) |
| 2026-12-11 | `fc9e472` (`PR #18`) | `Build & Test` ([48897366484](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48897366484)), `Ref Compat` ([48897366392](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48897366392)), `CodeQL` ([48897366355](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48897366355)), `bench.yml` ([48897362547](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48897362547), [48899628175](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48899628175)) | `22/23` | Shared `tools/ci_apt_install.sh` (`0` reruns; Run 1/3 post-hardening: `Build & Test` max `15.40 min` / `apt` `0–44 s`, `Ref Compat` `8.42–11.88 min` / `apt` `42–53 s`); `48897362547` **FAIL** (dispatched invalid codec key names `ref_tak_p4m,halac_normal` after Wine64/Wine32 setup passed); `48899628175` `1/1` (`takx_p0,ref_p4m,halac_0` in `2m10s`, `apt` `57 s`) |
| 2026-12-11 | `141ba14` (`PR #18` merge) | `Build & Test` ([48900329347](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48900329347)), `Ref Compat` ([48900329355](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48900329355)), `CodeQL` ([48900329321](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48900329321)) | `21/21` | `main` push CI on PR #18 merge (`0` reruns; Run 2/3 post-hardening: `Build & Test` max `11.83 min` / `apt` `1–30 s`, `Ref Compat` `8.20–11.92 min` / `apt` `54–56 s`) |
| 2026-12-12 | `8eab04e` (`PR #19`) | `Build & Test` ([48902624955](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48902624955)), `Ref Compat` ([48902624851](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48902624851)), `CodeQL` ([48902624951](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48902624951)), `bench.yml` ([48902624979](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48902624979)) | `22/22` | `bench.yml` drift gate (`--compare` byte-identical `9a49327d...`) & PR trigger (`0` reruns; Run 3/3 post-hardening: `Build & Test` max `13.55 min` / `apt` `0–44 s`, `Ref Compat` `8.88–10.02 min` / `apt` `50–59 s`) |
| 2026-12-12 | `4e267c3` (`PR #19` merge) | `Build & Test` ([48906242417](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48906242417)), `Ref Compat` ([48906242319](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48906242319)), `CodeQL` ([48906242476](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48906242476)) | `21/21` | `main` push CI on PR #19 merge (`0` reruns; `macOS ARM64` `11m4s`) |
| 2026-12-12 | `299a1f3` (`PR #20`) | `Build & Test` ([48908406557](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48908406557)), `Ref Compat` ([48908406376](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48908406376)), `CodeQL` ([48908406419](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48908406419)), `bench.yml` ([48908406819](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48908406819)) | `22/22` | Restored `30`/`25` min timeouts (`13.00`/`10.30` min max) & `v2.5.1` prep (`0` codec/`stream_hashes.json` changes; `bench.yml` byte-identical `9a49327d...`; `0` reruns) |
| 2026-12-12 | `8f1cba7` (`v2.5.1` tag) | `Build & Test` ([48911602470](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48911602470)), `Ref Compat` ([48911602496](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48911602496)), `CodeQL` ([48911602423](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48911602423)) | `21/21` | Release-gate `main` push CI on `v2.5.1` (`0` reruns; cov `90.17%` / `95.32%` / `87.65%` / `78.36%`) |
| 2026-12-12 | `8f1cba7` (`v2.5.1`) | `Public Corpus Benchmark` ([48913142665](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48913142665)), `Release` ([48913142638](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48913142638)) | `9/9` | `bench.yml` `--compare` byte-identical `9a49327d...`; `Release` `6/6` archives verified matching `SHA256SUMS.txt` (`0` mismatches) + SLSA attestations |
| 2026-12-12 | `2f9291b` (`feat/public-corpus-v2`) | `Public Corpus Benchmark` ([48917096020](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48917096020)) | `0/0` | **FAIL**: workflow syntax error (GitHub Actions rejected `matrix.corpus` inside job-level `if:`; fixed via `fromJson` matrix in `b3718cb`) |
| 2026-12-12 | `b3718cb` (`feat/public-corpus-v2`) | `Public Corpus Benchmark` ([48917121346](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48917121346), `corpus=v2`) | `0/1` | **FAIL (bootstrap)**: benchmarked all `18` codecs × `20` tracks bit-exact in `44m47s` (SHA-256 `d43f8549...`); `Verify` failed because `docs/assets/benchmark_public_v2.json` was not committed yet |
| 2026-12-12 | `956e4c0` (`PR #21`) | `Build & Test` ([48922248786](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48922248786)), `Ref Compat` ([48922248822](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48922248822)), `CodeQL` ([48922248879](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48922248879)), `Public Corpus Benchmark` ([48922248846](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48922248846)) | `23/23` | Corpus v2 (`benchmark_public_v2.json` `d43f8549...`, `20/20` bit-exact in `46m27s`) & v1 (`9a49327d...`, `27m11s`) both passed `--compare`; `0` reruns |
| 2026-12-12 | `3e7528e` (`PR #21` merge) | `Build & Test` ([48927152050](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48927152050)), `Ref Compat` ([48927152411](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48927152411)), `CodeQL` ([48927152014](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48927152014)) | `21/21` | `main` push CI on PR #21 merge (`0` reruns) |
| 2026-12-12 | `4b3f464` (`fix/p2-regression`) | `Public Corpus Benchmark` ([48930579047](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48930579047)) | `1/1` | Negative Item 7 test: v1 `-p2` `22,742,160` B, `392.27B` MACs (`1.4255x` `> 5%`; archived in `docs/assets/experiments/bench_item7_neg_48930579047.json`) |
| 2026-12-12 | `77c5a3b` (`feat/2.6.0-encoder-search`) | `Public Corpus Benchmark` ([48937288160](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48937288160)) | `2/2` | v1 `-p3` `22,575,591` B (`3.03x`), v2 `-p3` `+23,079` B (`> 0.02%`) |
| 2026-12-12 | `5d7837b` (`PR #22` att1) | `Build & Test` ([48943637457](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48943637457)), `Ref Compat` ([48943637474](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48943637474)), `CodeQL` ([48943637540](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48943637540)), `bench.yml` ([48943637452](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48943637452)) | `22/23` | **FAIL (`Code Quality`)**: `clang-format==23.1.5` diff on `src/takx/` (fixed in `7c8f42b`) |
| 2026-12-12 | `7c8f42b` (`PR #22`) | `Build & Test` ([48949017991](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48949017991)), `Ref Compat` ([48949017988](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48949017988)), `CodeQL` ([48949018020](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48949018020)), `bench.yml` ([48949017979](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48949017979)) | `23/23` | **Closed unmerged (negative)**: v2 `-p3` `43,471,066` B (`+22,838` B / `+0.0522% > 0.02%`; archived `docs/assets/experiments/bench_item8_neg_pr22_v2_48949017979.json`) & `-p2` `1.36–1.43x` MACs (`> 5%`) |
| 2026-12-12 | `fdce0a2` (`PR #23`) | `Build & Test` ([48952668122](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48952668122)), `Ref Compat` ([48952668110](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48952668110)), `CodeQL` ([48952668111](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48952668111)), `Public Corpus Benchmark` ([48952668100](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48952668100)) | `23/23` | Item 6 Corpus v2 finish: 14 source-page licences verified (`2026-12-12`), widened `bench.yml` PR/push triggers, updated `README.md` (`benchmark_public_v2.json` `e14e8993...`); `0` reruns |
| 2026-12-12 | `f272d34` (`PR #23` merge) | `Build & Test` ([48955990368](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48955990368)), `Ref Compat` ([48955990378](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48955990378)), `CodeQL` ([48955990401](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48955990401)), `Public Corpus Benchmark` ([48955990454](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48955990454)) | `23/23` | `main` push CI on PR #23 merge (`0` reruns; `bench.yml` `--compare` byte-identical on both v1 & v2) |
| 2026-12-12 | `2bb8956` (`exp/item7-p2-budget`) | `Public Corpus Benchmark` ([48957384587](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48957384587), `takx_p2`, v1+v2) | `2/2` | Exp 7.1 `-p2` PASS: v1 `22,741,653` B (`-2,527` B vs `2.5.1`, `-987` B vs `2.4.0`), v2 `43,732,006` B (`-4,098` B), `1.0000x` MACs on both |
| 2026-12-12 | `0a2b720` (`exp/item8-p3-v2fix`) | `Public Corpus Benchmark` ([48958703467](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48958703467), `takx_p3`, v1+v2) | `2/2` | Negative Exp 8.11: `24k` `-p3` frames -> v1 `22,590,086` B (`+0.0602% > 0.02%`; archived `docs/assets/experiments/bench_exp8_11_v1_48958703467.json`), v2 `43,468,059` B (`+0.0456%`) |
| 2026-12-12 | `a54f702` (`exp/item8-p3-v2fix`) | `Public Corpus Benchmark` ([48959944775](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48959944775), `takx_p3,takx_p4m`, v1+v2) | `2/2` | Exp 8.12 Item 8 PASS: `-p3` `22,575,770` B (`3.0332x` vs `2.4.0` MACs), v2 `-p3` `43,449,728` B (`+0.0035%`), v2 `-p4m` `43,382,303` B (`-0.0906%`) |
| 2026-12-12 | `091bdad` (`exp/item9-monotonic`) | `Public Corpus Benchmark` ([48961956821](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48961956821), `takx`, v1+v2) | `2/2` | Exp 9.1: `0/20` `p0..p4`, Track 17 `73,231` B, 4 `p4m>p4` (`01`/`03`/`04`/`08`), v1 `-p4m` `22,545,898` B (`+0.0594% > 0.02%`) |
| 2026-12-12 | `723386d` (`exp/item9-monotonic`) | `Public Corpus Benchmark` ([48964695117](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48964695117), `takx`, v1+v2) | `2/2` | Exp 9.2: `0/6` v1 (`22,529,279` B), `2` v2 violations (`08`/`15`), `-p4m` MACs `1.2382x` v1 / `1.1819x` v2 (`> 1.10x`) |
| 2026-12-12 | `556605e` (`exp/item9-monotonic`) | `Public Corpus Benchmark` ([48967159444](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48967159444), `takx`, v1+v2) | `2/2` | Exp 9.3: `0/6` v1 & `0/20` v2 violations, `-p4m` MACs `1.1581x` v1 (`> 1.10x`) / `1.0979x` v2 |
| 2026-12-12 | `14bf3ce` (`exp/item9-monotonic`) | `Public Corpus Benchmark` ([48969783988](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48969783988), `takx`, v1+v2) | `2/2` | Exp 9.4 (ALL Item 7/8/9 PASS): v1 `-p2` `22,741,653` (`1.0000x`), `-p3` `22,575,770` (`3.0332x` vs `2.4.0`), `-p4m` `22,531,583` (`0.9639x`, `0/6` viol); v2 `-p4m` `43,345,389` (`0.9557x`, `0/20` viol), Track 17 `73,209` B (`-1,401` vs Ref TAK) |
| 2026-12-12 | `c4897cf` (local revert check) | `bench_public.py --check-monotonic` on `2.5.1` vs `2.6.0` JSONs | `2/2` | Revert proof: exits `1` on `2.5.1` (`2` v1 / `11` v2 violations across `9` tracks); exits `0` on `2.6.0` JSONs (`0`/`0` violations) |
| 2026-12-12 | `8a6d37b` (`PR #24`) | `Build & Test` ([48972192363](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48972192363)), `Ref Compat` ([48972192368](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48972192368)), `CodeQL` ([48972192444](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48972192444)), `Public Corpus Benchmark` ([48972192371](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48972192371)) | `23/23` | Items 7/8/9 shipped codec changes (`94/94` stream hashes `0` overrides across 7 targets; `50/50` unit; `v1` `e3124b98...` `22m52s` & `v2` `07db3e07...` `27m59s` both `--check-monotonic` + `--compare` PASS; `0` reruns) |
| 2026-12-12 | `1882408` (`PR #24` merge) | `Build & Test` ([48975401263](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48975401263)), `Ref Compat` ([48975401314](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48975401314)), `CodeQL` ([48975401249](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48975401249)), `Public Corpus Benchmark` ([48975401256](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48975401256)) | `23/23` | `main` push CI on PR #24 merge (`0` reruns; cov `89.95%` / `95.23%` / `87.45%` / `78.00%`; `bench.yml` `--check-monotonic` + `--compare` PASS on both v1 & v2) |
| 2026-12-12 | `d60a014` (`PR #25`) | `Build & Test` ([48980422922](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48980422922)), `Ref Compat` ([48980422802](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48980422802)), `CodeQL` ([48980422813](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48980422813)), `Timing Ratio` ([48980422938](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48980422938)) | `22/22` | Item 10 `timing.yml` (`1h50m44s`, v1 AB/BA median-of-5 `v2.5.1` vs `01ab8fe`, enc `1.01x`/`0.99x`/`0.98x`/`1.10x`/`0.96x`/`0.99x`, dec `1.01x`/`1.00x`/`1.00x`/`1.02x`/`1.00x`/`0.97x`, archived `docs/assets/experiments/timing_260_vs_251_48980422938.json`; `0` reruns) |
| 2026-12-12 | `9ec7a32` (`PR #25` merge) | `Build & Test` ([48991553211](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48991553211)), `Ref Compat` ([48991553180](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48991553180)), `CodeQL` ([48991553189](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48991553189)), `Public Corpus Benchmark` ([48991553207](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48991553207)) | `23/23` | `main` push CI on PR #25 merge (`0` reruns; `bench.yml` v1 `27m1s` + v2 `44m31s` `--check-monotonic` + `--compare` PASS) |
| 2026-12-12 | `e926438` (`PR #26`) | `Build & Test` ([48996233733](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48996233733)), `Ref Compat` ([48996233730](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48996233730)), `CodeQL` ([48996233890](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48996233890)), `Public Corpus Benchmark` ([48996233794](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48996233794)) | `23/23` | `2.6.0` release prep (`check_docs.py --tag v2.6.0` PASS; `bench.yml` v1 `21m2s` + v2 `34m25s` `--check-monotonic` + `--compare` PASS; `0` reruns) |
| 2026-12-12 | `b887f07` (`v2.6.0` tag) | `Build & Test` ([49000131812](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49000131812)), `Ref Compat` ([49000131838](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49000131838)), `CodeQL` ([49000131809](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49000131809)), `Public Corpus Benchmark` ([49000131935](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49000131935)) | `23/23` | Release-gate `main` push CI on `b887f07` (`0` reruns; cov `89.96%` / `95.23%` / `87.46%` / `78.23%`; 7 targets `94/94` stream hashes `0` overrides) |
| 2026-12-12 | `b887f07` (`v2.6.0`) | `Release` ([49004866369](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49004866369)), `Public Corpus Benchmark` ([49004866365](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49004866365)), `Timing Ratio` ([49004866483](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49004866483)) | `11/11` | `v2.6.0` tag runs (`0` reruns): `Release` `6/6` assets verified vs `SHA256SUMS.txt` (`0` mismatches) + SLSA attestations; `bench.yml` v1 `e3124b98...` & v2 `07db3e07...` PASS; `timing.yml` (`2h12m25s`) enc `1.02x`/`0.97x`/`0.96x`/`1.09x`/`0.95x`/`0.98x`, dec `1.01x`/`1.01x`/`1.00x`/`1.02x`/`1.00x`/`0.97x` (archived `docs/assets/experiments/timing_v260_vs_v251_49004866483.json`) |
| 2026-12-12 | `f4754d2` (`PR #27`) | `Build & Test` ([49018774834](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49018774834)), `Ref Compat` ([49018774831](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49018774831)), `CodeQL` ([49018774845](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49018774845)) | `21/21` | `v2.6.0` release-verification record update (`16/16` + `4/4` + `1/1`, `0` reruns) |
| 2026-12-12 | `7544181` (`PR #27` merge) | `Build & Test` ([49020047608](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49020047608)), `Ref Compat` ([49020047596](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49020047596)), `CodeQL` ([49020047775](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49020047775)), `Public Corpus Benchmark` ([49020047675](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49020047675)) | `23/23` | `main` push CI on PR #27 merge (`16/16` + `4/4` + `1/1` + `2/2`, `0` reruns) |
| 2026-12-13 | `7544181` (`main`) | `Scheduled libFuzzer Fuzzing` `scheduled` ([49147996280](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49147996280)) | `4/4` | `schedule` event (`2026-12-13T18:37:41Z`, `2.6.0` code): `1,094,415` total runs in `121 s`/target, `0` crashes (`fuzz_takx_decode` `136,424` / `cov: 6668` / `llvm-cov` recovery hits `1.52k`/`8`/`60`/`3`, `fuzz_takxc_decode` `100,303` / `cov: 3263`, `fuzz_tak_decode` `110,281` / `cov: 1313`, `fuzz_io_containers` `747,407` / `cov: 1370`) |
| 2026-12-13 | `805546b` (`PR #28`) | `Build & Test` ([49178308678](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49178308678)), `Ref Compat` ([49178308662](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49178308662)), `CodeQL` ([49178308720](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49178308720)) | `20/21` | **FAIL (`CodeQL`)**: Dependabot bumped only `codeql-action/init` (`4.39.6` vs `analyze` `4.39.5`); closed, superseded by PR #36 |
| 2026-12-13 | `4531e68` (`PR #29`) | `Build & Test` ([49178315786](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49178315786)), `Ref Compat` ([49178315784](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49178315784)), `CodeQL` ([49178315813](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49178315813)) | `20/21` | **FAIL (`CodeQL`)**: Dependabot bumped only `codeql-action/analyze` (`4.39.6` vs `init` `4.39.5`); closed, superseded by PR #36 |
| 2026-12-14 | `7544181` (`main`) | `Public Corpus Benchmark` `scheduled` ([49383684603](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49383684603)), `CodeQL` `scheduled` ([49394806964](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/49394806964)) | `3/3` | Weekly `schedule` runs on `main` (`2/2` + `1/1`, `0` reruns) |
| 2026-12-18 | `e90704d` (`PR #36`) | `Build & Test` ([50207700513](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50207700513)), `Ref Compat` ([50207700522](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50207700522)), `CodeQL` ([50207700504](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50207700504)) | `21/21` | Combined `github/codeql-action` `4.39.6` bump + Dependabot grouping (`16/16` + `4/4` + `1/1`, `0` reruns); superseded PRs #28 and #29 |
| 2026-12-18 | `f8a5f86` (`PR #36` merge) | `Build & Test` ([50209831598](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50209831598)), `Ref Compat` ([50209831569](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50209831569)), `CodeQL` ([50209831584](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50209831584)), `Public Corpus Benchmark` ([50209831720](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50209831720)) | `23/23` | `main` push CI on PR #36 merge (`16/16` + `4/4` + `1/1` + `2/2`, `0` reruns) |
| 2026-12-18 | `2502ff8` (`PR #37`) | `Build & Test` ([50210029101](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50210029101)), `Ref Compat` ([50210029114](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50210029114)), `CodeQL` ([50210029228](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50210029228)) | `21/21` | Docs-only `2.6.0` record correction, scheduled fuzz & branch disposition (`16/16` + `4/4` + `1/1`, `0` reruns); superseded `e150a91` (`50209944002`–`50209944023`) and `aac4159` (`50209992421`–`50209992551`) cancelled by concurrency after fixing UTF-8 encoding |
| 2026-12-18 | `ca34a2b` (`PR #39` revert proof) | `Build & Test` ([50219073975](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50219073975/job/154881929964)) | `0/1` (cancelled rest) | **Intentional FAIL** proving `test_encoder_v260.cpp` guards: `Linux ASan + UBSan Fuzzing (Clang)` job `154881929964` ran `PASS=50, FAIL=3, TOTAL=53` (failed `encoder_v260_p2_rans_planning_recovery` L102, `encoder_v260_preset_carryover_and_nesting` L230, `encoder_v260_8bit_low_sr_frame_cap_and_roundtrip` L334); remaining workflows (`50219073968`, `50219073990`, `50219074064`) cancelled immediately after capture |
| 2026-12-18 | `e55d19e` (`PR #37` merge) | `Build & Test` ([50218914269](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50218914269)), `Ref Compat` ([50218914270](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50218914270)), `CodeQL` ([50218914335](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50218914335)), `Public Corpus Benchmark` ([50218914242](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50218914242)) | `23/23` | `main` push CI on PR #37 merge (`16/16` + `4/4` + `1/1` + `2/2`, `0` reruns) |
| 2026-12-18 | `0119b03` (`PR #39`) | `Build & Test` ([50219529714](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50219529714)), `Ref Compat` ([50219529882](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50219529882)), `CodeQL` ([50219529863](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50219529863)), `Public Corpus Benchmark` ([50219529717](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50219529717)) | `23/23` | Item 3: `test_encoder_v260.cpp` (`53/53` unit), `fuzz_takx_encode` + 13 seeds (`469` replays), temporary `profile.yml`; `0` reruns; `bench.yml` byte-identical to `2.6.0` |
| 2026-12-18 | `c0b5f4d` (`main`) | `Scheduled libFuzzer Fuzzing` `manual` ([50224091230](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50224091230)) | `5/5` | Item 3 acceptance (`600 s`/target, `workflow_dispatch`): `4,794,588` total runs, `0` crashes, `0` mismatches (`fuzz_takx_encode` `4,622` / `cov: 16141` / `ft: 63858` / `corp: 1241/3726Kb` / `rss: 743Mb`; `fuzz_takx_decode` `410,683` / `cov: 7465` / recovery hits `2.23k`/`21`/`80`/`4`; `fuzz_takxc_decode` `558,042` / `cov: 3507`; `fuzz_tak_decode` `630,625` / `cov: 1327`; `fuzz_io_containers` `3,190,616` / `cov: 1566`) |
| 2026-12-18 | `c0b5f4d` (`main`) | `Encoder Profile (gprof)` `manual` ([50224093562](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50224093562)) | `1/1` | Item 4 profiling (`2.6.0`-equivalent encoder, `ubuntu-24.04` kernel `7.0.0-1018-aws`; temporary `profile.yml` — dispatched under display name `Encoder Profile (perf)` — hit `perf_event_paranoid=4` blocking `perf record`, so GCC `gprof` `-pg -O3` `-tn1` ran on `10 s` excerpts of `01_chopin`/`04_mozart`/`06_bach` at `-p3` & `-p4m`); archived in `docs/assets/experiments/profile_260_gprof_50224093562.txt`; temporary `.github/workflows/profile.yml` deleted |
| 2026-12-18 | `c0b5f4d` (`PR #39` merge) | `Build & Test` ([50224077968](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50224077968)), `Ref Compat` ([50224078095](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50224078095)), `CodeQL` ([50224078024](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50224078024)), `Public Corpus Benchmark` ([50224077840](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50224077840)) | `23/23` | `main` push CI on PR #39 merge (`16/16` + `4/4` + `1/1` + `2/2`, `0` reruns) |
| 2026-12-18 | `5acd689` (`PR #38`) | `Build & Test` ([50224647533](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50224647533)), `Ref Compat` ([50224647563](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50224647563)), `CodeQL` ([50224647522](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50224647522)) | `21/21` | Dependabot grouped `github/codeql-action` `4.39.6 -> 4.39.7` (`16/16` + `4/4` + `1/1`, `0` reruns); pre-rebase `2fc9964` also passed `21/21` (`50210072011`, `50210072032`, `50210072058`) before Dependabot auto-rebased onto `c0b5f4d` |
| 2026-12-18 | `bbee2de` (`PR #40` pass 1) | `Build & Test` ([50230315074](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50230315074)), `Ref Compat` ([50230315031](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50230315031)), `CodeQL` ([50230315102](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50230315102)), `Public Corpus Benchmark` ([50230315064](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50230315064)) | `21/23` | `Build & Test` (`16/16`, `54/54` unit incl. ARM64 NEON parity, `94/94` stream hashes), `Ref Compat` (`4/4`), `CodeQL` (`1/1`) all PASS (`0` reruns); **FAIL (`bench.yml` `--compare` step only, `154918524777`/`154918524519`)**: fresh JSONs (`f7fc4966...` v1, `c6bef1d0...` v2) matched `v2.6.0` on every compressed byte count, per-track entry, and all 10 existing `work` keys, differing solely by the two newly added `rans_plan_ops`/`rans_plan_calls` keys |
| 2026-12-18 | `1f73fec` (`PR #38` merge) | `Build & Test` ([50232289813](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50232289813)), `Ref Compat` ([50232290019](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50232290019)), `CodeQL` ([50232289938](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50232289938)), `Public Corpus Benchmark` ([50232289949](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50232289949)) | `23/23` | `main` push CI on PR #38 merge (`16/16` + `4/4` + `1/1` + `2/2`, `0` reruns) |
| 2026-12-18 | `8e8635a` (`PR #40`) | `Build & Test` ([50234890550](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50234890550)), `Ref Compat` ([50234890623](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50234890623)), `CodeQL` ([50234890556](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50234890556)), `Public Corpus Benchmark` ([50234890478](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50234890478)) | `23/23` | Item 4 final pass after committing refreshed `benchmark_public*.json` & merging `1f73fec` (`16/16` + `4/4` + `1/1` + `2/2`, `0` reruns; `bench.yml` `--compare` PASS on both v1 & v2) |
| 2026-12-18 | `bbee2de` (`PR #40` pre-tag) | `Public Corpus Timing Ratio` `manual` ([50230310864](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50230310864)) | `1/1` | Item 4 timing vs `v2.6.0` (Corpus v1, AB/BA median of 5, `0` B delta on all 6 presets, `1h29m`, archived `docs/assets/experiments/timing_270_vs_260_50230310864.json`): enc `1.28x`/`1.18x`/`1.48x`/`1.57x`/`1.61x`/`1.95x`, dec `0.99x`/`1.00x`/`1.04x`/`1.03x`/`1.03x`/`1.04x` (all pass `>= 1.25x` on `-p3`/`-p4`/`-p4m` and `>= 0.98x` on all presets; note: PR #40 merged `68 s` before this run logged its `-p4m` completion) |
| 2026-12-18 | `6414073` (`PR #40` merge) | `Build & Test` ([50241786743](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50241786743)), `Ref Compat` ([50241786851](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50241786851)), `CodeQL` ([50241786693](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50241786693)), `Public Corpus Benchmark` ([50241786544](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50241786544)) | `23/23` | `main` push CI on PR #40 merge (`16/16` + `4/4` + `1/1` + `2/2`, `0` reruns) |
| 2026-12-18 | `62b4bea` (`PR #41`) | `Build & Test` ([50247947867](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50247947867)), `Ref Compat` ([50247947801](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50247947801)), `CodeQL` ([50247947735](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50247947735)), `Public Corpus Benchmark` ([50247947897](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50247947897)) | `23/23` | `v2.7.0` release prep: `### Historical measurements`, `2.7.0` bump, `release.yml` artifact embedding, `timing_270_vs_260_50230310864.json` (`16/16` + `4/4` + `1/1` + `2/2`, `0` reruns) |
| 2026-12-18 | `77184c5` (`PR #41` merge) | `Build & Test` ([50252071577](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50252071577)), `Ref Compat` ([50252071470](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50252071470)), `CodeQL` ([50252071485](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50252071485)), `Public Corpus Benchmark` ([50252071632](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50252071632)) | `23/23` | `main` push CI on PR #41 merge (`0` reruns; cov `90.19%` lines / `95.21%` fn / `87.72%` reg / `78.30%` br across 59 files, archived in `docs/assets/coverage_summary.json`; `bench.yml` v1 `f7fc4966...` & v2 `c6bef1d0...` PASS) |
| 2026-12-18 | `77184c5` (`main`) | `Public Corpus Timing Ratio` `manual` ([50252074636](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50252074636)) | `1/1` | Timing vs `v2.6.0` on `main` `77184c5` (Corpus v1, AB/BA median of 5, `0` B delta on all 6 presets, `1h33m`, archived `docs/assets/experiments/timing_v270_vs_v260_50252074636.json`): enc `1.29x`/`1.18x`/`1.47x`/`1.56x`/`1.61x`/`1.95x`, dec `0.98x`/`1.01x`/`1.03x`/`1.02x`/`1.03x`/`1.03x` |
| 2026-12-18 | `b621c2c` (`PR #42` dry-run) | `Release` `workflow_dispatch` ([50263689992](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50263689992)) | `1/1` (6 build + 1 publish skipped) | Dry-run (`skip_builds=true`, `expect_gate_fail=true`, job `155028332129`): `check_docs.py` PASS, `verify_release_notes.py --mode self-test` `12/12` PASS, live gate rejected `b621c2c` (exit `1`: missing/queued push workflows + timing run + semicolon boundary at `README.md:458`, fixed to comma in follow-up commit) |
| 2026-12-18 | `b621c2c` (`PR #42` pass 1) | `Build & Test` ([50263689327](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50263689327)), `Ref Compat` ([50263689336](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50263689336)), `CodeQL` ([50263689203](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50263689203)), `Public Corpus Benchmark` ([50263689425](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50263689425)) | `23/23` | `2.7.0` fuzz & record fixes pass 1 (`16/16` + `4/4` + `1/1` + `2/2`, `0` reruns; `bench.yml` `--compare` PASS on both v1 & v2) |
| 2026-12-18 | `b621c2c` (`PR #42` fuzz 1) | `Scheduled libFuzzer Fuzzing` `manual` ([50263685836](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50263685836)) | `4/5` (`fuzz_takx_encode` floor FAIL) | `1800 s` `fuzz_takx_encode` (`target_filter`, `min_multiframe_per_preset=100`, 1 worker, `-O1` ASan+UBSan, job `155028317139`): **`0` crashes, `0` mismatches, `0` timeouts** (`Done 757 runs in 1807 s`, `cov: 17850`, `ft: 65906`, `corp: 423/816Kb`, `rss: 760Mb`, 4 `slow-unit` `18–31 s` on stereo `-p4`/`-p4m`); `FUZZ_TAKX_ENCODE_MULTIFRAME_SUMMARY total_inputs=750 p0=77/141 p1=92/152 p2=16/140 p3=24/59 p4=40/125 p4m=33/133` — **missed `>= 100` floor** due to `-O1` single-worker throughput and `18–31 s` stereo / unsplit high-SR `-p2..p4m` inputs; addressed in follow-up commit (`-O2` with full ASan+UBSan when `TAKX_BUILD_FUZZERS=ON`, `-jobs=2 -workers=2`, lean single-frame fallback, mono-weighted expansion retaining 1–6 ch coverage, +4 mono seeds) |
| 2026-12-18 | `78e25ad` (`PR #42` fuzz 2) | `Scheduled libFuzzer Fuzzing` `manual` ([50270944943](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50270944943)) | `4/5` (`fuzz_takx_encode` timeout FAIL) | `1800 s` `fuzz_takx_encode` (2 workers, `-O2` ASan+UBSan, `-timeout=30`, job `155052874374`): **`0` crashes, `0` mismatches**; both workers aborted during seed loading (exit `70`) on `seed_mf_p4m_s16_2ch_8k.bin` (`timeout-3aade34d...`, `30–34 s` inside `TakxCodec::encode_stream` under 2-worker ASan+UBSan+`fuzzer-no-link` load); `PR #42` `78e25ad` `CodeQL` `50270956391` passed, queued `50270956651`/`50270956340`/`50270956420` cancelled/superseded |
| 2026-12-18 | `01ea03c` (`PR #42` pass 3) | `Build & Test` ([50273965625](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50273965625)), `Ref Compat` ([50273965723](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50273965723)), `CodeQL` ([50273965650](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50273965650)), `Public Corpus Benchmark` ([50273965630](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50273965630)) | `22/23` (1 infra cancel) | `Ref Compat` (`4/4`), `CodeQL` (`1/1`), `bench.yml` (`2/2`, `--compare` PASS), and `15/16` of `Build & Test` passed; only `Library Consumer (find_package - macOS ARM64)` (`155063225962`) was cancelled after `25m15s` in queue with no runner assigned (empty `runner_name`) |
| 2026-12-18 | `01ea03c` (`PR #42` fuzz 3) | `Scheduled libFuzzer Fuzzing` `manual` ([50273956279](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50273956279)) | `4/5` (`p0`/`p1` floor FAIL) | `1800 s` `fuzz_takx_encode` (4 workers on 4 vCPUs / 15 GiB RAM, `-O2` ASan+UBSan, `-timeout=180`, job `155063059098`): **`0` crashes, `0` mismatches, `0` timeouts** (all 4 workers exited `0`, `slowest=30 s`, `rss=663–713 MB`, `cov=16792–16819`, `ft=63868–63932`, `2,551` libFuzzer runs); `FUZZ_TAKX_ENCODE_MULTIFRAME_COMBINED workers=4 total_inputs=2533 p0=71/290 p1=71/328 p2=131/299 p3=168/677 p4=222/306 p4m=430/633` — `p2..p4m` all exceeded `100`, while `p0`/`p1` missed by `29` because `p0`/`p1` seeds still lacked `prefer_low_sr` (`0x10`) and mono-weighted expansion (`!expand_multich`); fixed in `1dbf651` (+2 mono `p0`/`p1` seeds -> `25`) |
| 2026-12-18 | `1dbf651` (`PR #42` pass 4) | `Build & Test` ([50280541087](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50280541087)), `Ref Compat` ([50280541143](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50280541143)), `CodeQL` ([50280541073](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50280541073)), `Public Corpus Benchmark` ([50280541150](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50280541150)) | `23/23` | `16/16` + `4/4` + `1/1` + `2/2` (`0` reruns; `bench.yml` `--compare` PASS on both v1 & v2; `25` encoder seeds replayed) |
| 2026-12-18 | `1dbf651` (`PR #42` fuzz 4) | `Scheduled libFuzzer Fuzzing` `manual` ([50280526176](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50280526176)) | `4/5` (`p1`/`p2`/`p4` floor FAIL) | `1800 s` `fuzz_takx_encode` (4 shared-corpus workers, `-O2` ASan+UBSan, `-timeout=180`, job `155085387229`): **`0` crashes, `0` mismatches, `0` timeouts** (all 4 workers exited `0`, `slowest=59 s` on `seed_mf_p4m_s16_2ch_8k.bin`, `rss=576–593 MB`, `cov=15904–15934`, `ft=57247–57320`, `1,432` libFuzzer runs); `FUZZ_TAKX_ENCODE_MULTIFRAME_COMBINED workers=4 total_inputs=1407 p0=363/471 p1=73/145 p2=97/165 p3=130/170 p4=73/198 p4m=141/258` — shared-corpus reloading caused 4x duplicate slow-unit execution and entropic preset skew (`p0=363` vs `p1=73`/`p4=73`); re-planned to 4-lane isolated-corpus (`-reload=0`) preset-balanced scheduling via optional `TAKX_FUZZ_PRESET` |
| 2026-12-18 | `fc9ce56` (`PR #42` fuzz 5) | `Scheduled libFuzzer Fuzzing` `manual` ([50288970669](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50288970669)) | `4/5` (`p4` floor FAIL) | `1800 s` `fuzz_takx_encode` (4 isolated-corpus preset-balanced lanes, 9 workers, `-reload=0`, `-O2` ASan+UBSan, `-timeout=180`, job `155114008021`): **`0` crashes, `0` mismatches, `0` timeouts** (all 9 workers exited `0`, `rss=509–636 MB`, `13,139` libFuzzer runs); `FUZZ_TAKX_ENCODE_MULTIFRAME_COMBINED workers=9 total_inputs=13046 p0=1703/7176 p1=208/1935 p2=111/586 p3=106/1957 p4=56/832 p4m=114/560` — `5/6` presets passed `>= 100`; only `p4` missed (`56/832 = 6.7%`) because the 13 single-frame seeds (up to `17 KB`) kept `p2..p4m` workers mutating single-frame inputs; follow-up `9a7c77f` seeded `p2..p4m` from compact `seed_mf_<preset>_*` files (`fc9ce56` PR CI: `CodeQL` `50288978708` & `Ref Compat` `50288978629` passed; `50288978634`/`50288978766` superseded) |
| 2026-12-18 | `9a7c77f` (`PR #42` pass 6) | `Build & Test` ([50295964638](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50295964638)), `Ref Compat` ([50295964692](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50295964692)), `CodeQL` ([50295964760](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50295964760)), `Public Corpus Benchmark` ([50295964890](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50295964890)) | `23/23` | `16/16` + `4/4` + `1/1` + `2/2` (`0` reruns; `bench.yml` `--compare` PASS on both v1 & v2) |
| 2026-12-18 | `9a7c77f` (`PR #42` fuzz 6) | `Scheduled libFuzzer Fuzzing` `manual` ([50295954439](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50295954439)) | `4/5` (`p2`/`p4` floor FAIL) | `1800 s` `fuzz_takx_encode` (4 isolated lanes, 9 workers, `-O2` ASan+UBSan, `-timeout=180`, job `155137635611`): **`0` crashes, `0` mismatches, `0` timeouts** (all 9 workers exited `0`, `rss=430–594 MB`, `6,046` libFuzzer runs); `FUZZ_TAKX_ENCODE_MULTIFRAME_COMBINED workers=9 total_inputs=5971 p0=898/3460 p1=250/1595 p2=73/85 p3=253/593 p4=84/85 p4m=147/153` — `p0`/`p1`/`p3`/`p4m` all passed `>= 100`; in `p2` and `p4`, the single 2ch stereo seed dominated the lane (`10.0 s/MF` and `16.7 s/MF` vs mono `p3` `2.8 s/MF`) because stereo hit extra decorrelation edges; follow-up commit splits `p2`/`p4`/`p4m` into dedicated mono + stereo slices so both channel topologies run without starving mono |

---

## Branch Disposition

Remote repository cleanup performed `2026-12-18` (leaving only `main` on `origin`):

| Branch | Head Commit | Pull Request | Action & Reason |
| :--- | :--- | :--- | :--- |
| `feat/cheaper-encoder-search` | `5a6b9a8005e5` | — | Deleted (`0` commits ahead of `main`; `bench_item5_v16_48797213792.json` archived in `docs/assets/experiments/`). |
| `bench/5a-work-counter-baseline` | `7aa4e07b769c` | — | Deleted (`git cherry origin/main` = `- 17d6e58`, `range-diff` equal to `d087226` already in `main`; `bench_240_work_baseline_48778906455.json` archived in `docs/assets/experiments/`). |
| `feat/2.6.0-encoder-search` | `7c8f42b0e60f` | [#22](https://github.com/mkduncan/TAKX-Audio-Codec/pull/22) (closed) | Deleted after confirming nothing in its 13 changed files is missing from `main` (superseded by PR #24; `bench_item8_neg_pr22_v2_48949017979.json` archived; commits retained at `refs/pull/22/head`). |
| `exp/format-2.2-oracles` | `b54e4fca319f` | [#30](https://github.com/mkduncan/TAKX-Audio-Codec/pull/30) (closed) | Opened and closed unmerged citing `docs/EXPERIMENTS.md` Items 9.1–9.5 (`oracle_v22_report_48759315790.json` archived; commits retained at `refs/pull/30/head`), then deleted. |
| `exp/item7-p2-budget` | `2bb89565346a` | [#31](https://github.com/mkduncan/TAKX-Audio-Codec/pull/31) (closed) | Opened and closed unmerged citing `docs/EXPERIMENTS.md` Exp 7.1 (stacked in PR #24; commits retained at `refs/pull/31/head`), then deleted. |
| `exp/item8-p3-v2fix` | `a54f702e4262` | [#32](https://github.com/mkduncan/TAKX-Audio-Codec/pull/32) (closed) | Opened and closed unmerged citing `docs/EXPERIMENTS.md` Exp 8.11–8.12 (`bench_exp8_11_v1_48958703467.json` archived; commits retained at `refs/pull/32/head`), then deleted. |
| `exp/item9-monotonic` | `14bf3ce8a54e` | [#33](https://github.com/mkduncan/TAKX-Audio-Codec/pull/33) (closed) | Opened and closed unmerged citing `docs/EXPERIMENTS.md` Exp 9.1–9.4 (Exp 9.4 shipped via PR #24; commits retained at `refs/pull/33/head`), then deleted. |
| `feat/long-to-short-nlms` | `8851ba342f08` | [#34](https://github.com/mkduncan/TAKX-Audio-Codec/pull/34) (closed) | Opened and closed unmerged citing `docs/EXPERIMENTS.md` Item 6 (merged via PR #13; `bench_item6_long_short_48778914257.json` archived; commits retained at `refs/pull/34/head`), then deleted. |
| `fix/p2-regression` | `4b3f464123b9` | [#35](https://github.com/mkduncan/TAKX-Audio-Codec/pull/35) (closed) | Opened and closed unmerged citing `docs/EXPERIMENTS.md` Item 7 (neg) (`bench_item7_neg_48930579047.json` archived; commits retained at `refs/pull/35/head`), then deleted. |
| `dependabot/github_actions/github/codeql-action/init-4.39.6` | `805546b65c87` | [#28](https://github.com/mkduncan/TAKX-Audio-Codec/pull/28) (closed) | Closed unmerged (CodeQL version mismatch `49178308720`), superseded by PR #36, then deleted. |
| `dependabot/github_actions/github/codeql-action/analyze-4.39.6` | `4531e68bff2e` | [#29](https://github.com/mkduncan/TAKX-Audio-Codec/pull/29) (closed) | Closed unmerged (CodeQL version mismatch `49178315813`), superseded by PR #36, then deleted. |
| `chore/codeql-action-4.39.6` | `e90704d21737` | [#36](https://github.com/mkduncan/TAKX-Audio-Codec/pull/36) (merged -> `f8a5f86`) | Merged (`21/21` green) and deleted; left `origin` holding `main` only. |
| `docs/correct-2.6.0-record` | `2502ff89da40` | [#37](https://github.com/mkduncan/TAKX-Audio-Codec/pull/37) (merged -> `e55d19e`) | Merged (`21/21` green) and deleted (Items 1 & 2). |
| `feat/encoder-tests-fuzz` | `0119b0303b93` | [#39](https://github.com/mkduncan/TAKX-Audio-Codec/pull/39) (merged -> `c0b5f4d`) | Merged (`23/23` green) and deleted (Item 3 + temporary `profile.yml`; 600 s `fuzz_takx_encode` acceptance clean in `50224091230`). |
| `dependabot/github_actions/codeql-action-e3816ebe21` | `5acd689e7052` | [#38](https://github.com/mkduncan/TAKX-Audio-Codec/pull/38) (merged -> `1f73fec`) | Merged (`21/21` green, grouped `github/codeql-action` `4.39.6 -> 4.39.7`) and deleted. |
| `feat/encoder-perf` | `8e8635af5f3f` | [#40](https://github.com/mkduncan/TAKX-Audio-Codec/pull/40) (merged -> `6414073`) | Merged (`23/23` green, Item 4 byte-identical encoder speedup + planning work counter; note: merged `68 s` before `timing.yml` `50230310864` logged `-p4m`) and deleted. |
| `chore/release-2.7.0` | `62b4beaa87e5` | [#41](https://github.com/mkduncan/TAKX-Audio-Codec/pull/41) (merged -> `77184c5`) | Merged (`23/23` green, `v2.7.0` release prep) and deleted. |

---

## Recorded Runs

### Run 1 — Baseline ASan + UBSan (Unit, Conformance, Fuzz Replays, Hostile Fuzz) on `b1c2ff6` (`4d1a96f` code)

- **Commit**: `b1c2ff6` (code identical to `4d1a96f` / tag `v2.2.0`; only `docs/VERIFICATION.md` added; clean tree)
- **Date**: 2026-12-07
- **Machine**: Honor MagicBook, Intel Core i5-1135G7 (4c/8t, AVX2/FMA), Windows 10 x64 (`ProcessorAffinity = 0x0F`)
- **Toolchain**: Clang `23.1.6` (`x86_64-pc-windows-msvc`), CMake `4.4.4`, Ninja `1.13.2`, `-DCMAKE_BUILD_TYPE=RelWithDebInfo -DENABLE_SANITIZERS=ON -DTAKX_WERROR=ON -DTAKX_REQUIRE_PYTHON=ON`, `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1`, `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`
- **Commands**:
  1. `cmake -S . -B build/baseline_san -G Ninja -DCMAKE_CXX_COMPILER="C:/Program Files/LLVM/bin/clang++.exe" -DCMAKE_BUILD_TYPE=RelWithDebInfo -DENABLE_SANITIZERS=ON -DTAKX_WERROR=ON -DTAKX_REQUIRE_PYTHON=ON && cmake --build build/baseline_san --parallel 2`
  2. `ctest --test-dir build/baseline_san -V -R "^(cpp_unit_tests|conformance_vectors|fuzz_corpus_replay_takx|fuzz_corpus_replay_takxc|fuzz_corpus_replay_tak|fuzz_corpus_replay_io)$" --output-on-failure`
  3. `ctest --test-dir build/baseline_san -V -R "^sanitizer_fuzz_suite$" --output-on-failure`
- **Duration**: 107.09 s (core ASan CTest) + 101.46 s (`sanitizer_fuzz_suite`)
- **Counts**:
  - `cpp_unit_tests`: **40/40 PASS**
  - `fuzz_corpus_replay_takx`: **126 replayed, PASS**
  - `fuzz_corpus_replay_takxc`: **126 replayed, PASS**
  - `fuzz_corpus_replay_tak`: **15 replayed, PASS**
  - `fuzz_corpus_replay_io`: **104 replayed, PASS**
  - `conformance_vectors`: **446/446 PASS**
  - `sanitizer_fuzz_suite`: **34/34 PASS**, **320 fuzz streams**, `san_hits=0`
- **N1 observation (honest note)**: Defect **N1** (outer cleanup guard calling `close()` on a destroyed inner-block `std::ofstream` during exception unwinding in `src/takx/takx_decode.cpp:71-96`, `src/takx/takx_encode.cpp:58-103`, and `src/tak_compat/tak_encoder.cpp:86-124`) is confirmed real C++20 stack use-after-scope UB by source inspection. Windows Clang (`x86_64-pc-windows-msvc`) does not emit ASan stack-use-after-scope poisoning across MSVC SEH exception unwinding, so Windows ASan did not abort on `conformance_vectors` even though Linux Itanium-ABI ASan would; N1 is still fixed unconditionally in the next commit.
- **Logs**: `build/verification_logs/baseline_asan_b1c2ff6.log`, `build/verification_logs/baseline_san_fuzz_b1c2ff6.log`

### Run 2 — Baseline Release Build (18/18 CTest + Scalar Conformance) on `b1c2ff6` (`4d1a96f` code)

- **Commit**: `b1c2ff6` (code identical to `4d1a96f` / tag `v2.2.0`; clean tree)
- **Date**: 2026-12-07
- **Machine**: Honor MagicBook, Intel Core i5-1135G7 (4c/8t, AVX2/FMA), Windows 10 x64 (`ProcessorAffinity = 0x0F`)
- **Toolchain**: Clang `23.1.6` Release (`-DTAKX_WERROR=ON -DTAKX_REQUIRE_PYTHON=ON`), CMake `4.4.4`, Ninja `1.13.2`, Python `3.12.10` / `3.13`
- **Commands**:
  1. `cmake --build build --parallel 2 && ctest --test-dir build --output-on-failure`
  2. `TAKX_DISABLE_SIMD=1 TAKC_BIN=build/bin/takc.exe python tests/test_conformance.py`
- **Duration**: 758.67 s (all 18 CTest suites, incl. `roundtrip_suite` 810/810 in 446.73 s) + 4.40 s (scalar conformance)
- **Counts**:
  - CTest Release: **18/18 PASS**, 0 FAIL, 0 SKIP (`cpp_unit_tests`, `fuzz_corpus_replay_{takx,takxc,tak,io}`, `library_example`, `cli_version`, `cli_formats`, `conformance_vectors` 446/446, `reference_decoder_conformance` 128/128, `stream_hash_manifest` 74/74, `tak_compat_extended` 81/81, `decorrelation_fixtures` 4/4, `takx_codec_suite` 69/69, `multiformat_cli_suite` 61/61, `loud_stereo_suite` 36/36, `generate_test_wavs` 270/270, `roundtrip_suite` 810/810)
  - `TAKX_DISABLE_SIMD=1` scalar conformance: **446/446 PASS**, 0 FAIL
- **Logs**: `build/verification_logs/baseline_rel_b1c2ff6.log`, `build/verification_logs/baseline_scalar_conf_b1c2ff6.log`

### Run 3 — Post-N1 ASan + UBSan Suite on `3e6c372`

- **Commit**: `3e6c372` (`Fix N1 stack use-after-scope UB in file cleanup guards and add regression test`; clean tree)
- **Date**: 2026-12-07
- **Machine**: Honor MagicBook, Intel Core i5-1135G7 (4c/8t, AVX2/FMA), Windows 10 x64 (`ProcessorAffinity = 0x0F`)
- **Toolchain**: Clang `23.1.6` (`x86_64-pc-windows-msvc`), CMake `4.4.4`, Ninja `1.13.2`, `-DCMAKE_BUILD_TYPE=RelWithDebInfo -DENABLE_SANITIZERS=ON -DTAKX_WERROR=ON -DTAKX_REQUIRE_PYTHON=ON`, `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1`, `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`
- **Command**:
  `cmake --build build/baseline_san --parallel 2 && ctest --test-dir build/baseline_san -V -R "^(cpp_unit_tests|conformance_vectors|fuzz_corpus_replay_takx|fuzz_corpus_replay_takxc|fuzz_corpus_replay_tak|fuzz_corpus_replay_io|sanitizer_fuzz_suite)$" --output-on-failure`
- **Duration**: 171.73 s (build + 7 CTest suites: `cpp_unit_tests` 1.41 s, 4 replays 0.92 s, `conformance_vectors` 41.01 s, `sanitizer_fuzz_suite` 128.32 s)
- **Counts**: **7/7 CTest suites PASS**, 0 FAIL, 0 SKIP:
  - `cpp_unit_tests`: **41/41 PASS** (includes new `file_cleanup_guards_no_use_after_scope_on_failure` covering `TakxCodec::decode_file`, `TakxCodec::encode_file`, and `takenc::Encoder::encode_file` mid-PCM failure)
  - `fuzz_corpus_replay_takx`: **126 replayed, PASS**
  - `fuzz_corpus_replay_takxc`: **126 replayed, PASS**
  - `fuzz_corpus_replay_tak`: **15 replayed, PASS**
  - `fuzz_corpus_replay_io`: **104 replayed, PASS**
  - `conformance_vectors`: **446/446 PASS**
  - `sanitizer_fuzz_suite`: **34/34 PASS**, **320 fuzz streams**, `san_hits=0`
- **Log**: `build/verification_logs/n1_asan_3e6c372.log`

### Run 4 — D6 Baseline Byte-for-Byte Comparison (`v2.1.1` `31a6b3b` vs `cbfad84`)

- **Commits**: `31a6b3b` (tag `v2.1.1`, built in detached scratch worktree `build/wt_31a6b3b`) vs `cbfad84` (`fix/2.2.1` clean tree, post-N1 and post-D4 `2^48`)
- **Date**: 2026-12-07
- **Machine**: Honor MagicBook, Intel Core i5-1135G7 (4c/8t, AVX2/FMA), Windows 10 x64 (`ProcessorAffinity = 0x0F`)
- **Toolchain**: Clang `23.1.6` Release (`x86_64-pc-windows-msvc`), CMake `4.4.4`, Ninja `1.13.2`, Python `3.12.10`
- **Scope**: 11 reproducible WAVs (all 7 `tests/fixtures/wavs/*.wav` + all 4 `tests/test_stream_hashes.py` Int8/Int16/Int24/Float32 WAVs) × 8 TAK-X modes (`-p0`, `-p1`, `-p2`, `-p3`, `-p4`, `-p4m`, `-pMax`, and hybrid `-p2 -lossy3 -c` checking both `.takx` and `.takxc`) at `-tn1` (default AVX2 and `TAKX_DISABLE_SIMD=1` scalar) + 10 integer WAVs × 3 TAK 2.3.3 modes (`-p0`, `-p2`, `-p4m`) at `-md5 -tn1`
- **Duration**: 1189.42 s (build `31a6b3b` + 118 byte-for-byte comparisons)
- **Counts**:
  - TAK-X `31a6b3b` default vs `cbfad84` default (AVX2): **88/88 IDENTICAL**, 0 DIFF
  - TAK-X `31a6b3b` default vs `cbfad84` scalar (`TAKX_DISABLE_SIMD=1`): **88/88 IDENTICAL**, 0 DIFF
  - TAK 2.3.3 `31a6b3b` default vs `cbfad84` default: **30/30 IDENTICAL**, 0 DIFF
- **Log**: `build/verification_logs/d6_compare_31a6b3b_vs_cbfad84.log`

### Run 5 — MSVC 32-bit Win32 (`/W4 /WX`, Release) Verification (`D9`, `D6`, `A3-01`) on `c2dda42`

- **Commit**: `c2dda42` (`Fix MSVC /W4 /WX C4244 narrowing warnings in conformance unit tests`; clean tree)
- **Date**: 2026-12-07
- **Machine**: Honor MagicBook, Intel Core i5-1135G7 (4c/8t, AVX2/FMA), Windows 10 x64 (`ProcessorAffinity = 0x0F`)
- **Toolchain**: MSVC `19.51.36263.0` (`Visual Studio 18 2026`, `Hostx64/x86/cl.exe` targeting **32-bit Win32**), CMake `4.4.4`, `-A Win32 -DTAKX_WERROR=ON -DTAKX_REQUIRE_PYTHON=ON`, `/W4 /WX /fp:precise`
- **Commands**:
  1. `cmake -S . -B build/msvc_x86 -G "Visual Studio 18 2026" -A Win32 -DTAKX_WERROR=ON -DTAKX_REQUIRE_PYTHON=ON && cmake --build build/msvc_x86 --config Release --parallel 2`
  2. `ctest --test-dir build/msvc_x86 -C Release -V -R "^(cpp_unit_tests|conformance_vectors|stream_hash_manifest|fuzz_corpus_replay_takx|fuzz_corpus_replay_takxc|fuzz_corpus_replay_tak|fuzz_corpus_replay_io)$" --output-on-failure`
- **Duration**: 43.94 s (incremental 1-TU build + 7 CTest suites; initial clean Win32 `/WX` build caught 2 `C4244` narrowing warnings in `tests/unit/test_conformance_rules_and_kat.cpp` which were fixed in `c2dda42`, zero warnings in all library/CLI sources)
- **Counts**: **7/7 CTest suites PASS**, 0 FAIL, 0 SKIP:
  - `cpp_unit_tests`: **42/42 PASS** on real 32-bit `size_t` (including **D9** `length_wrap_32bit_rejected`, **App1-A4** `11,184,809`-entry SeekTable cap, **D15**, **S1**, **S5**, **S8**, **S12**, **App2-A2**)
  - `conformance_vectors`: **446/446 PASS**
  - `stream_hash_manifest`: **82/82 PASS** (all 37 TAK-X `-p0..-p4m/-pMax` and TAK 2.3.3 hashes match Clang 23.1.6 x64 byte-for-byte on 32-bit MSVC!)
  - `fuzz_corpus_replay_{takx,takxc,tak,io}`: **126 / 126 / 15 / 104 replayed, PASS**
- **Logs**: `build/verification_logs/msvc_win32_8af10a0.log` (initial `/WX` catch), `build/verification_logs/msvc_win32_c2dda42.log` (clean 7/7 PASS)

### Run 6 — Rule 15 Revert Checks (11/11 Confirmed in Scratch Worktrees) on `c2dda42` / `687b8c4`

- **Commits**: `c2dda42` (`D4`, `D5`, `D9`, `D11`, `D13`, `D15`, `S1`, `S5`, `S8`, `S12`) and `687b8c4` (`D10`/`N2` after Rule 15 caught the earlier header-rejected test and it was fixed to `-ihs` incomplete trailing sample)
- **Date**: 2026-12-07
- **Machine**: Honor MagicBook, Intel Core i5-1135G7 (4c/8t, AVX2/FMA), Windows 10 x64 (`ProcessorAffinity = 0x0F`)
- **Toolchains**: Clang `23.1.6` Release, Clang `23.1.6` ASan+UBSan (`D11`), MSVC `19.51.36263.0` 32-bit Win32 (`D9`); all executed in detached scratch `git worktree`s (`build/wt_revert*`) removed immediately afterward (working tree never modified)
- **Duration**: 443.95 s (10 checks on `c2dda42`) + ~75 s (`D10`/`N2` check on `687b8c4`)
- **Results (11/11 REVERT-CONFIRMED — every test fails when its fix is reverted and passes with the fix)**:
  1. **D4** (`kLevinsonSafetyLimit` `2^48` -> `2^44`): `known_answer_predictor_arithmetic_from_spec` FAILED (`rc=1`)
  2. **D5** (hybrid 8-bit 96 kHz `FrameEncoder`): `takc -e -tak -p4 -lossy2 -c` FAILED (`rc=1`, `Error: Invalid planar PCM frame dimensions`)
  3. **D9** (`seek_index.hpp` `12u + cnt*12u` wrap on **32-bit MSVC Win32**): `length_wrap_32bit_rejected` FAILED (`rc=1`, `vector too long`)
  4. **D10 / N2** (`tak_encoder.cpp` in-place truncation on `-ihs` incomplete trailing sample): `file_cleanup_guards_no_use_after_scope_on_failure` FAILED (`unit_fail=True`) AND CLI destroyed sentinel (`exists=False, clobbered=True`)
  5. **D11 / N6** (`pcm_containers.cpp` MS-ADPCM `int` prediction & unclamped `delta` under **Clang UBSan**): `io_containers_memory_safety_and_hangs` ABORTED (`rc=3`, `runtime error: signed integer overflow: 768 * 7962381 cannot be represented in type 'int'`)
  6. **D13** (`native_qoa.cpp` trailing bytes): `io_containers_memory_safety_and_hangs` FAILED (`rc=1`)
  7. **D15** (`takx_decode.cpp` `--seek` sidecar MD5 when `HasMd5 == 0`): `guards_for_d15_s1_s5_s8_s12_and_app2_a2` FAILED (`rc=1`)
  8. **S1** (`takx_decode.cpp` post-frame `WaveMeta`): `guards_for_d15_s1_s5_s8_s12_and_app2_a2` FAILED (`rc=1`)
  9. **S5** (`takx_decode.cpp` corrupt CRC-valid SeekTable fallback): `guards_for_d15_s1_s5_s8_s12_and_app2_a2` FAILED (`rc=1`)
  10. **S8** (`takx_decode.cpp` `CorrFrame` CRC before `< 12` size under `--seek`): `guards_for_d15_s1_s5_s8_s12_and_app2_a2` FAILED (`rc=1`)
  11. **S12** (`takx_decode.cpp` lossy int sample range check under `--seek`): `guards_for_d15_s1_s5_s8_s12_and_app2_a2` FAILED (`rc=1`)
- **Logs**: `build/verification_logs/revert_checks_c2dda42.log`, `build/verification_logs/revert_n2_687b8c4.log`

### Run 7a — Final `2.2.1` Clang 23.1.6 Release (18/18 CTest, Scalar Conformance & Single-Command Compile) on `3b620d6`

- **Commit**: `3b620d6fcf78939660bea4508dfa1ab53a0717b3` (clean `fix/2.2.1` tree; zero source/test/build changes after this commit)
- **Date**: 2026-12-07
- **Machine**: Honor MagicBook, Intel Core i5-1135G7 (4c/8t, AVX2/FMA), Windows 10 x64 (`ProcessorAffinity = 0x0F`)
- **Toolchain**: Clang `23.1.6` Release (`x86_64-pc-windows-msvc`, `-DTAKX_WERROR=ON -DTAKX_REQUIRE_PYTHON=ON`), CMake `4.4.4`, Ninja `1.13.2`, Python `3.12.10` / `3.13`, `ffmpeg 9.0.2`
- **Commands**:
  1. `cmake --build build --parallel 2` (0 warnings under `-Wall -Wextra -Wpedantic -Werror`)
  2. `ctest --test-dir build -V --output-on-failure`
  3. `TAKX_DISABLE_SIMD=1 TAKC_BIN=build/bin/takc.exe python tests/test_conformance.py`
  4. README single-command build: `clang++ -std=c++20 -O2 -Wall -Wextra -Wpedantic -Werror -Iinclude src/takx/*.cpp src/io/*.cpp src/tak_compat/*.cpp src/cli/*.cpp -o <tmp>/takc_onecmd.exe` + `-version` smoke test
- **Duration**: 543.20 s (18 CTest suites) + ~146 s (build, scalar conformance, single-command build) = 689.4 s total
- **Counts**:
  - CTest Release: **18/18 PASS**, 0 FAIL (`SKIP=2` inside `tak_compat_extended` for FFmpeg `.ape`/`.shn` encoders):
    - `cpp_unit_tests`: **43/43 PASS** (0.56 s)
    - `fuzz_corpus_replay_takx`: **157 replayed, PASS** (0.07 s)
    - `fuzz_corpus_replay_takxc`: **146 replayed, PASS** (0.06 s)
    - `fuzz_corpus_replay_tak`: **17 replayed, PASS** (0.04 s)
    - `fuzz_corpus_replay_io`: **136 replayed, PASS** (0.04 s)
    - `library_example`: **PASS** (`TAKX Audio Codec 2.2.1 library example OK: 1908 B / 17640 B PCM (MD5 verified, byte-exact WAV)`, 0.15 s)
    - `cli_version`, `cli_formats`: **PASS** (0.02 s each)
    - `conformance_vectors` (AVX2): **611/611 PASS** (8.01 s)
    - `reference_decoder_conformance`: **162/162 PASS** (4.95 s)
    - `stream_hash_manifest`: **82/82 PASS** (26.60 s)
    - `tak_compat_extended`: **97/97 PASS, SKIP=2** (12.91 s)
    - `decorrelation_fixtures`: **4/4 PASS** (0.22 s)
    - `takx_codec_suite`: **78/78 PASS** (incl. 11 fresh-encode `reference_decoder.py` cross-checks, 80.10 s)
    - `multiformat_cli_suite`: **61/61 PASS, SKIP=0** (`ffmpeg=yes`, 47.32 s)
    - `loud_stereo_suite`: **36/36 PASS** (37.91 s)
    - `generate_test_wavs`: **270/270 PASS** (35.01 s)
    - `roundtrip_suite`: **810/810 PASS** (289.15 s)
  - `TAKX_DISABLE_SIMD=1` scalar conformance: **611/611 PASS**, 0 FAIL
  - Single-command `clang++ -std=c++20 -O2 -Wall -Wextra -Wpedantic -Werror`: **0 warnings, PASS**, printed `TAKX Audio Codec 2.2.1`
- **Logs**: `build/verification_logs/final_221_clang_rel.log`, `build/verification_logs/final_221_scalar_conf.log`

### Run 7b — Final `2.2.1` Reference `Takc.exe 2.3.3` Compatibility Matrices & Fixture Verification on `3b620d6`

- **Commit**: `3b620d6fcf78939660bea4508dfa1ab53a0717b3` (clean tree)
- **Date**: 2026-12-07
- **Machine**: Honor MagicBook, Intel Core i5-1135G7 (4c/8t, AVX2/FMA), Windows 10 x64 (`ProcessorAffinity = 0x0F`)
- **Toolchain**: `build/bin/takc.exe` (Clang `23.1.6` Release), Reference `Takc.exe 2.3.3` (SHA-256 `a78a96a6fb7c0a83dfa6d2ed9156f11a51a5f1deed97187c18b24def82dbc195`), Git Bash `sh.exe`, Python `3.12.10`
- **Commands**:
  1. `python tests/test_decoder_matrix.py`
  2. `python tests/test_encoder_matrix.py --shard 0/3` (and `1/3`, `2/3`)
  3. `python tests/test_loud_stereo.py` (with `TAKC_EXE` set)
  4. `sh tests/takdecomp_matrix.sh`
  5. `python tests/regenerate_ref_fixtures.py --verify-only`
- **Duration**: 361.7 s
- **Counts**: **1,208/1,208 reference checks PASS**, 0 FAIL, 0 SKIP:
  - `test_decoder_matrix.py`: **270/270 PASS**
  - `test_encoder_matrix.py`: **270 + 270 + 270 = 810/810 PASS**
  - `test_loud_stereo.py` (with `Takc.exe`): **48/48 PASS**
  - `takdecomp_matrix.sh`: **69/69 PASS**
  - `regenerate_ref_fixtures.py --verify-only`: **11/11 PASS** (verified `D17` odd 1-byte WAV footer & 20-sample partial final frames)
- **Log**: `build/verification_logs/final_221_ref_compat.log`

### Run 8 — Final `2.2.1` MSVC `19.51` x64 & 32-bit Win32 (`/W4 /WX`, Release) Verification & Release Smoke Tests on `3b620d6`

- **Commit**: `3b620d6fcf78939660bea4508dfa1ab53a0717b3` (clean tree)
- **Date**: 2026-12-07
- **Machine**: Honor MagicBook, Intel Core i5-1135G7 (4c/8t, AVX2/FMA), Windows 10 x64 (`ProcessorAffinity = 0x0F`)
- **Toolchain**: MSVC `19.51.36263.0` (`Visual Studio 18 2026`), CMake `4.4.4`, `/W4 /WX /fp:precise`, `-DTAKX_WERROR=ON -DTAKX_REQUIRE_PYTHON=ON`
- **Commands**:
  1. `cmake -S . -B build/msvc_x64 -G "Visual Studio 18 2026" -A x64 -DTAKX_WERROR=ON -DTAKX_REQUIRE_PYTHON=ON && cmake --build build/msvc_x64 --config Release --parallel 2`
  2. `cmake -S . -B build/msvc_x86 -G "Visual Studio 18 2026" -A Win32 -DTAKX_WERROR=ON -DTAKX_REQUIRE_PYTHON=ON && cmake --build build/msvc_x86 --config Release --parallel 2`
  3. CTest on both builds covering `cpp_unit_tests`, `conformance_vectors`, `stream_hash_manifest`, `fuzz_corpus_replay_{takx,takxc,tak,io}`, `library_example`, `cli_version`, `cli_formats`, and `decorrelation_fixtures` (exact `release.yml` smoke test)
- **Duration**: 331.8 s (both builds + 10 core CTests each) + 24.04 s (`release.yml` 6-suite smoke tests on both builds)
- **Counts**:
  - **MSVC x64 (`/W4 /WX`)**: **0 compiler warnings**, **11/11 CTest suites PASS**: `cpp_unit_tests` **43/43**, `conformance_vectors` **611/611**, `stream_hash_manifest` **82/82**, `fuzz_corpus_replay_{takx,takxc,tak,io}` **157 / 146 / 17 / 136** (456 inputs), `decorrelation_fixtures` **4/4**, `library_example`, `cli_version`, `cli_formats`
  - **MSVC 32-bit Win32 (`/W4 /WX`)**: **0 compiler warnings**, **11/11 CTest suites PASS**: `cpp_unit_tests` **43/43** on real 32-bit `size_t`, `conformance_vectors` **611/611**, `stream_hash_manifest` **82/82** (byte-identical to Clang x64 & MSVC x64!), `fuzz_corpus_replay_{takx,takxc,tak,io}` **157 / 146 / 17 / 136** (456 inputs), `decorrelation_fixtures` **4/4**, `library_example`, `cli_version`, `cli_formats`
- **Logs**: `build/verification_logs/final_221_msvc_x64.log`, `build/verification_logs/final_221_msvc_x86.log` *(clarification recorded 2026-12-08: these two log files contain the 6 + 4 = **10** core CTest suites each; the 11th distinct suite, `decorrelation_fixtures` 4/4, ran during the separate `release.yml` 6-suite smoke run prior to packaging whose stdout was not appended to these two logs — see Run 13 & follow-up CI runs for full 18/18 Windows MSVC CI evidence)*

### Run 9 — Final `2.2.1` Clang 23.1.6 ASan + UBSan Suite on `3b620d6`

- **Commit**: `3b620d6fcf78939660bea4508dfa1ab53a0717b3` (clean tree)
- **Date**: 2026-12-07
- **Machine**: Honor MagicBook, Intel Core i5-1135G7 (4c/8t, AVX2/FMA), Windows 10 x64 (`ProcessorAffinity = 0x0F`)
- **Toolchain**: Clang `23.1.6` (`RelWithDebInfo`, `-DENABLE_SANITIZERS=ON -DTAKX_WERROR=ON -DTAKX_REQUIRE_PYTHON=ON`), `ASAN_OPTIONS=detect_leaks=0:halt_on_error=1:abort_on_error=1`, `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`
- **Command**:
  `cmake --build build/baseline_san --parallel 2 && ctest --test-dir build/baseline_san -V -R "^(cpp_unit_tests|conformance_vectors|fuzz_corpus_replay_.*|sanitizer_fuzz_suite)$" --output-on-failure`
- **Duration**: 659.8 s (build + 437.47 s CTest)
- **Counts**: **7/7 CTest suites PASS**, 0 FAIL, 0 SKIP, **`san_hits=0`**:
  - `cpp_unit_tests`: **43/43 PASS**
  - `fuzz_corpus_replay_{takx,takxc,tak,io}`: **157 / 146 / 17 / 136 = 456 replayed, PASS** (incl. 29 committed seeds & 5 concatenated `.takx`+`.takxc` pairs)
  - `conformance_vectors`: **611/611 PASS** (107.93 s)
  - `sanitizer_fuzz_suite`: **35/35 PASS**, **336 fuzz streams**, `san_hits=0` (324.76 s)
- **Log**: `build/verification_logs/final_221_asan_ubsan.log`

### Run 10 — Final `2.2.1` Static Analysis (`clang-tidy`), Formatting, Benchmarks & Drift Checks on `3b620d6`

- **Commit**: `3b620d6fcf78939660bea4508dfa1ab53a0717b3` (clean tree)
- **Date**: 2026-12-07
- **Machine**: Honor MagicBook, Intel Core i5-1135G7 (4c/8t, AVX2/FMA), Windows 10 x64
- **Toolchains**: `clang-tidy 23.1.6` (`--warnings-as-errors='*'` with both `bugprone-implicit-widening-of-multiplication-result` and `bugprone-misplaced-widening-cast` enabled), pinned `clang-format 23.1.5`, Python `3.12.10`, `ffmpeg 9.0.2`, Reference `Takc.exe 2.3.3`
- **Results**:
  - `clang-tidy`: **49/49 translation units CLEAN**, 0 findings (`build/verification_logs/final_221_static_and_pkg.log`)
  - `clang-format 23.1.5 --dry-run --Werror`: **0 formatting diffs**
  - `python tools/check_docs.py --tag v2.2.1`: **PASS** (version `2.2.1`, benchmark math & native schema, coverage table, charts, MIT fixtures, SPDX + Copyright headers, MIT purity, `0 i/crlf` in git index)
  - `python tools/benchmark.py --dir <clean_18_syn> --glob "44100_2ch_*_*.wav" --presets full --skip-decode --json docs/assets/benchmark_synthetic.json` (18 files, `3,730,860` B PCM, `takc 2.2.1`, `FFmpeg 9.0.2`, `Takc.exe 2.3.3`): **PASS**, 100% lossless bit-exact verified (`build/verification_logs/benchmark_syn18_221.log`)
  - `python tools/benchmark.py --extended --json docs/assets/benchmark_extended.json` (7 high-res/multichannel formats, `takc 2.2.1`, `FFmpeg 9.0.2`): **PASS**, 100% lossless bit-exact verified (`build/verification_logs/benchmark_221.log`)

### Run 11 — Final `2.2.1` Clang `23.1.6` Source-Based Coverage (`llvm-cov`) & N3 Verification on `3b620d6`

- **Commit**: `3b620d6fcf78939660bea4508dfa1ab53a0717b3` (clean tree)
- **Date**: 2026-12-07
- **Machine**: Honor MagicBook, Intel Core i5-1135G7 (4c/8t, AVX2/FMA), Windows 10 x64 (`ProcessorAffinity = 0x0F`)
- **Toolchain**: Clang `23.1.6` (`RelWithDebInfo`, `-DTAKX_WERROR=ON -DTAKX_REQUIRE_PYTHON=ON`, `-fprofile-instr-generate -fcoverage-mapping`), `llvm-profdata` / `llvm-cov` `23.1.6`
- **Commands**:
  1. `ctest --test-dir build/cov_221 -V -R "^(cpp_unit_tests|library_example|conformance_vectors|stream_hash_manifest|tak_compat_extended|decorrelation_fixtures|takx_codec_suite|multiformat_cli_suite|loud_stereo_suite|fuzz_corpus_replay_.*)$" --output-on-failure`
  2. Isolated **N3** profile run: `build/cov_221/bin/takx_fuzz_replay_takxc.exe tests/fuzz/corpus/takxc tests/conformance/vectors tests/conformance/invalid`
  3. `llvm-profdata merge -sparse --input-files=...` & `llvm-cov export --summary-only` across `takc.exe`, `takx_unit_tests.exe`, `takx_library_example.exe` (`-ignore-filename-regex='tests[\\/]|examples[\\/]'`)
- **Duration**: 624.32 s (13/13 CTest suites; ~930 s total incl. instrumented build & merge)
- **Counts**:
  - Coverage CTest: **13/13 PASS** (`574` merged `.profraw` files)
  - **Total (`57` executable files under `include/` + `src/`; `version.hpp` has 0 functions)**:
    - Lines: **89.67%** (`26,331/29,365`)
    - Functions: **95.17%** (`768/807`)
    - Regions: **87.24%** (`17,756/20,352`)
    - Branches: **77.61%** (`11,962/15,413`)
  - Per-component lines: `takx_core` **96.37%** (`13,168/13,664`), `tak_compat` **89.88%** (`7,742/8,614`), `tak_io` **80.99%** (`3,281/4,051`), `cli` **70.49%** (`2,140/3,036`); exported to `docs/assets/coverage_summary.json`
  - **N3 isolated replay proof** (`llvm-cov show` on `takx_fuzz_replay_takxc.exe` with `n3.profdata` alone): `read_seq_corr_frame` (`src/takx/takx_decode.cpp:598-632`) executed **4×** (header parse, CRC-32 check, alignment check, return), and all three correction decoders executed (`apply_correction_int`: **2×**, `apply_correction_float32`: **1×**, `apply_correction_float64`: **1×**)
- **Log**: `build/verification_logs/final_221_cov.log`

### Run 12 — Final `2.2.1` Packaging, MIT-Only Leak Check & Consumer Projects on `3b620d6`

- **Commit**: `3b620d6fcf78939660bea4508dfa1ab53a0717b3` (clean tree)
- **Date**: 2026-12-07
- **Machine**: Honor MagicBook, Intel Core i5-1135G7 (4c/8t, AVX2/FMA), Windows 10 x64
- **Toolchain**: Clang `23.1.6` Release, CMake `4.4.4`, Ninja `1.13.2`
- **Results**:
  - `cmake --install build --component takx_mit`: **0 LGPL files leaked**, `share/licenses/takx/{LICENSE,NOTICE}` present
  - `examples/find_package_consumer` (Release) against MIT-only prefix: **PASS** (`TAKX Audio Codec 2.2.1 library example OK: 1908 B / 17640 B PCM (MD5 verified, byte-exact WAV)`)
  - `examples/find_package_consumer` (Release) against full prefix: **PASS** (`TAKX Audio Codec 2.2.1 library example OK: 1908 B / 17640 B PCM (MD5 verified, byte-exact WAV)`)
  - `examples/fetchcontent_consumer` (Release): **PASS** (`TAKX Audio Codec 2.2.1 library example OK: 1908 B / 17640 B PCM (MD5 verified, byte-exact WAV)`)
- **Log**: `build/verification_logs/final_221_consumers.log`

---

## Release `v2.2.1` Artefact Checksums (Built Locally from Clean `3b620d6` MSVC `19.51` Release Trees)

Both archives below were packaged directly from the verified clean-tree MSVC `19.51.36263.0` Release binaries (Run 8) together with `LICENSE`, `LICENSE-LGPL-2.1`, `NOTICE`, and final `README.md`, then extracted and smoke-tested (`-version` check + byte-exact WAV -> `.takx` -> WAV SHA-256 round-trip):

| Artefact | Size (Bytes) | SHA-256 | Notes |
| :--- | ---: | :--- | :--- |
| `takx-windows-x64.zip` | `765,181` | `766d360d7484914620729ce0d02fc494485c27d43a3d7deb8afd51161b88b728` | Contains `takx-windows-x64/takc.exe` (`1,616,384` B, SHA-256 `bcdb9439e1855a61e3528734414b937b072e25c8523fad590dd3f7078c374647`), `LICENSE`, `LICENSE-LGPL-2.1`, `NOTICE`, `README.md` |
| `takx-windows-x86.zip` | `693,008` | `a969d6552e1d38f7f526bcdeb142382bc7e7417e625b04569a0c89f8ab26bce2` | Contains `takx-windows-x86/takc.exe` (`1,444,864` B, SHA-256 `48ee7cffaad709e6e58ac7557db6771430dddb5660805cdb5d650e09c4aa162e`), `LICENSE`, `LICENSE-LGPL-2.1`, `NOTICE`, `README.md` |
| `SHA256SUMS.txt` | `174` | `f384a32c867bd8e02cdd73efe18ee0787b5d447cfa69fbf3a6e274d5bc3da681` | Standard SHA-256 checksums for both Windows archives |

---

## CI Resumed (2026-12-08) — Baseline & Follow-Up Verification Runs

### Run 13 — Baseline CI on `main` / `v2.2.1` Commit `e8c787a` (First Independent CI Check After Actions Re-Enabled)

- **Commit**: `e8c787a2c715977ae55f4c1ca076f88d6458380f` (dispatched on `fix/2.2.1-followup` while equal to `main`, zero code changes)
- **Date**: 2026-12-08
- **Environment**: Standard free GitHub-hosted runners (`ubuntu-24.04`, `ubuntu-24.04-arm`, `macos-15`, `windows-2022`)
- **Workflow Runs**:
  1. **CodeQL (`codeql.yml`)** — `https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48157570848` — **SUCCESS** (`Analyze (C++)` passed in ~5m10s)
  2. **TAK 2.3.3 Reference Compatibility (`matrix_compat.yml`)** — `https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48157565506` — **FAILURE** (3/4 jobs passed, 1 failed):
     - `Encoder Matrix Shard 0/3`, `1/3`, `2/3` (Linux + Wine): **3/3 PASS** (`810/810` encoder matrix)
     - `Decoder, Loud Stereo & Integrity Matrix (Linux + Wine)`: `generate_test_wavs` **270/270**, `test_decoder_matrix` **270/270**, `test_loud_stereo` **48/48**, `takdecomp_matrix.sh` **67/69 PASS, 2 FAIL** (`ref acceptance (-st TKST)` and `ref acceptance (-lossy3 main)` passed raw POSIX paths to `run_ref` without `$(ref_path ...)` under Wine!)
  3. **Build & Test (`ci.yml`)** — `https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48157560185` — **FAILURE** (4/16 passed, 9 failed, 3 macOS cancelled by GitHub runner queue capacity):
     - `Library Consumer (find_package - Linux x64)`: **PASS** (full + `--component takx_mit` leak check)
     - `Library Consumer (find_package - Windows x64)`: **PASS** (full + `--component takx_mit` leak check)
     - `Library Consumer (FetchContent - Linux x64)`: **PASS**
     - `Library Consumer (FetchContent - Windows x64)`: **PASS**
     - `Linux x64 (Clang)`, `Linux ASan + UBSan Fuzzing (Clang)`, `Code Coverage (Linux Clang llvm-cov)`: **FAIL (build)** — bare `ptrdiff_t` (missing `std::ptrdiff_t` / `<cstddef>`) at `include/tak_decoder/simd_dot.hpp:444,468` under Linux libstdc++
     - `Code Quality (Docs, Format, Tidy, README Build Commands)`: **FAIL (clang-tidy-18)** — same `simd_dot.hpp:444,468` `ptrdiff_t` plus `bugprone-narrowing-conversions` on `? static_cast<int16_t>(...) : 0` at `src/io/pcm_containers.cpp:603,605`
     - `Linux x64 (GCC)`, `Linux ARM64 (GCC)`, `Linux x86 32-bit (GCC)`: **built with 0 warnings under `-Werror`**, passed **17/18** CTest suites (`cpp_unit_tests` 43/43, `conformance_vectors` 611/611, `reference_decoder_conformance` 162/162, `roundtrip_suite` 810/810, etc.), **FAIL** only on `stream_hash_manifest` (**67/82 PASS, 15 FAIL**): all 3 Linux architectures (`x64`, `ARM64`, `x86 -m32`) produced **bit-for-bit identical** glibc hashes across all 37 streams, matching Windows UCRT on all 9 TAK 2.3.3 presets and 13 lower TAK-X presets (`22/37`) while differing on 15 `p2+` / `p4m` TAK-X entries due to glibc vs UCRT `std::cos`/`std::log2` 0.5-ULP tie-breaks
     - `Windows x64 (MSVC)`, `Windows x86 (MSVC)`: **built with 0 warnings under `/W4 /WX`**, passed **17/18** CTest suites (including `stream_hash_manifest` **82/82**, `conformance_vectors` **611/611**, `roundtrip_suite` **810/810**, `decorrelation_fixtures` **4/4**, and the UTF-8 filename `café_αβγ_テスト` round-trip itself!), **FAIL** only on `tak_compat_extended` line 478 (`UnicodeEncodeError: 'charmap' codec` printing non-ASCII label to `cp1252` piped stdout under Python 3.14 on `windows-2022`)
     - `macOS ARM64`, `Library Consumer (find_package - macOS ARM64)`, `Library Consumer (FetchContent - macOS ARM64)`: **CANCELLED (GitHub infra)** — `"The job was not acquired by Runner of type hosted even after multiple attempts (macOS arm64 capacity constraints)"`
  4. **Scheduled libFuzzer Fuzzing (`fuzz.yml`, 60 s/target)** — `https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48157574807` — **FAILURE (4/4 workflow resolution)** — invalid pinned SHA `actions/upload-artifact@043fb46d1a93c77aae656e7c1c64a875d196a052` (should be `cf430e030ddbb5b0abf93d22962f4752f3646cd9` # v7.0.2)
- **Archived Failure Logs**: `build/verification_logs/baseline_ci_e8c787a/*.log`

### Run 14 — N1 Rule 15 Revert Check (Linux Itanium-ABI GCC `15.2.0` ASan + UBSan) on `f24628d`

- **Commit**: `f24628d` (executed in detached scratch `git worktree` `build/wt_n1_revert`, copied to WSL2 `/tmp`, immediately removed afterward; working tree never modified)
- **Date**: 2026-12-08
- **Machine / Environment**: WSL2 Ubuntu (`Linux 6.18.58.1-microsoft-standard-WSL2 x86_64`), `g++ (Ubuntu 15.2.0-16ubuntu1) 15.2.0`, `ASAN_OPTIONS=detect_leaks=0:detect_stack_use_after_scope=1:halt_on_error=1:abort_on_error=1`, `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`
- **Results**:
  - **Step 1 (Fixed `f24628d`)**: `g++ -std=c++20 -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined` built cleanly (`BUILD_FIXED_OBJS_RC=0`, `LINK_FIXED_RC=0`) and passed **`43/43` unit tests** (`[PASS] file_cleanup_guards_no_use_after_scope_on_failure`, `RUN_FIXED_RC=0`).
  - **Step 2 (N1 fix reverted)**: Reverting `3e6c372` in `src/tak_compat/tak_encoder.cpp` and running the exact same unit test binary immediately aborted with `RUN_REVERTED_RC=134`:
    `ERROR: AddressSanitizer: stack-use-after-scope ... in ~OutputGuard src/tak_compat/tak_encoder.cpp:93` -> `takenc::Encoder::encode_file` (`:142`) -> `tests/unit/test_security_hardening.cpp:812` (`[3024, 3536) 'os' (line 104)`).
- **Log**: `build/verification_logs/revert_n1_linux_asan.log`

### Run 15 — Follow-Up CI on `fix/2.2.1-followup` Commit `3ce637e` (24/25 Jobs Green; Exact Darwin Hashes Captured)

- **Commit**: `3ce637e3fb716a7246c01b91502dac18e782ec4d` (fixes `5aa5ab1`, `f24628d`, `3ce637e` on `fix/2.2.1-followup`; clean tree)
- **Date**: 2026-12-08
- **Environment**: Standard free GitHub-hosted runners (`ubuntu-24.04`, `ubuntu-24.04-arm`, `macos-15`, `windows-2022`)
- **Workflow Runs**:
  1. **TAK 2.3.3 Reference Compatibility (`matrix_compat.yml`)** — `https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48176532734` — **SUCCESS (4/4 jobs)**:
     - `Encoder Matrix Shard 0/3`, `1/3`, `2/3` (Linux + Wine): **810/810 PASS**
     - `Decoder, Loud Stereo & Integrity Matrix (Linux + Wine)`: `generate_test_wavs` **270/270**, `test_decoder_matrix` **270/270**, `test_loud_stereo` **48/48**, `takdecomp_matrix.sh` **69/69 PASS** (incl. `-st TKST` and `-lossy3` under Wine!)
  2. **CodeQL (`codeql.yml`)** — `https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48176538044` — **SUCCESS (1/1 job)** (`Analyze (C++)`)
  3. **Scheduled libFuzzer Fuzzing (`fuzz.yml`, 60 s/target)** — `https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48176542728` — **SUCCESS (4/4 jobs, 804,509 total fuzz executions, 0 crashes)**:
     - `libFuzzer (fuzz_takx_decode)`: `145,536` runs (61s), 0 crashes (`-fsanitize=fuzzer-no-link` + CRC-repairing `LLVMFuzzerCustomMutator`)
     - `libFuzzer (fuzz_takxc_decode)`: `76,035` runs (61s), 0 crashes (`-fsanitize=fuzzer-no-link` + CRC-repairing `LLVMFuzzerCustomMutator`)
     - `libFuzzer (fuzz_tak_decode)`: `36,205` runs (61s), 0 crashes
     - `libFuzzer (fuzz_io_containers)`: `546,733` runs (61s), 0 crashes
  4. **Build & Test (`ci.yml`)** — `https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48176528519` — **15/16 PASS, 1 FAIL (macOS `stream_hash_manifest` Darwin overrides)**:
     - `Linux x64 (GCC)`, `Linux x64 (Clang)`, `Linux ARM64 (GCC)`, `Linux x86 32-bit (GCC)`: **4/4 PASS** (0 warnings under `-Werror`, `18/18` CTest incl. `stream_hash_manifest` `82/82` and scalar parity)
     - `Windows x64 (MSVC)` (346.42s), `Windows x86 (MSVC)` (709.18s): **2/2 PASS** (0 warnings under `/W4 /WX`, **`18/18` CTest PASS** on both x64 and x86 — independently confirming full MSVC coverage beyond Run 8's 10 local log entries!)
     - `Linux ASan + UBSan Fuzzing (Clang)`: **PASS** (`7/7` CTest: `cpp_unit_tests` `43/43` incl. **N1** on Linux Itanium-ABI Clang ASan, `fuzz_corpus_replay_*` `456` inputs, `conformance_vectors` `611/611`, `sanitizer_fuzz_suite` `35/35` across `336` fuzz streams, `san_hits=0`)
     - `Code Quality (Docs, Format, Tidy, README Build Commands)`: **PASS** (`check_docs.py`, pinned `clang-format 23.1.5`, `clang-tidy-18 --warnings-as-errors='*'` with both widening checks enabled, README `cmake Ninja` + single-command `clang++`/`g++` `-Werror`)
     - `Code Coverage (Linux Clang llvm-cov)`: **PASS** (`13/13` CTest in 858.46s: **89.58%** lines `26,143/29,185`, **94.88%** functions `759/800`, **87.27%** regions `17,487/20,038`, **78.05%** branches `11,940/15,298` across `57` files; `takx_core` **96.22%** lines; artifact downloaded to `build/verification_logs/ci_cov_3ce637e/` and imported into `docs/assets/coverage_summary.json`)
     - `Library Consumer (find_package)` (full + MIT-only `--component takx_mit`) & `Library Consumer (FetchContent)` across **Linux x64, macOS ARM64, Windows x64**: **6/6 PASS**
     - `macOS ARM64`: built with 0 warnings under AppleClang `-Werror`, passed `17/18` CTest (`70/82` on `stream_hash_manifest`, matching Windows UCRT on `25/37` entries); the 12 exact `Darwin` `libSystem` high-preset hashes were captured from the CI log and added to `tests/conformance/stream_hashes.json` in commit `4db570e`.

### Run 16 — Full 21/21 Green CI on `2.2.2` Release Candidate Commit `e2eb527`

- **Commit**: `e2eb527ed39e12e44e286bac5ec490bc4decd33c` (`fix/2.2.1-followup`; clean tree; zero source/test/workflow changes after this commit)
- **Date**: 2026-12-08
- **Environment**: Standard free GitHub-hosted runners (`ubuntu-24.04`, `ubuntu-24.04-arm`, `macos-15`, `windows-2022`)
- **Workflow Runs (ALL 3 REQUIRED WORKFLOWS — 21/21 JOBS 100% GREEN)**:
  1. **Build & Test (`ci.yml`)** — `https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48190850690` — **SUCCESS (16/16 jobs)**:
     - `Linux x64 (GCC)`: **PASS** (0 warnings `-Werror`, `18/18` CTest + `TAKX_DISABLE_SIMD=1` scalar parity)
     - `Linux x64 (Clang)`: **PASS** (0 warnings `-Werror`, `18/18` CTest)
     - `Linux ARM64 (GCC)`: **PASS** (0 warnings `-Werror`, `18/18` CTest)
     - `Linux x86 32-bit (GCC)`: **PASS** (0 warnings `-Werror`, `18/18` CTest)
     - `macOS ARM64`: **PASS** (0 warnings AppleClang `-Werror`, **`18/18` CTest** in 665.20s incl. `stream_hash_manifest` `82/82` with Darwin `libSystem` overrides)
     - `Windows x64 (MSVC)`: **PASS** (0 warnings `/W4 /WX`, `18/18` CTest)
     - `Windows x86 (MSVC)`: **PASS** (0 warnings `/W4 /WX`, `18/18` CTest)
     - `Linux ASan + UBSan Fuzzing (Clang)`: **PASS** (`7/7` CTest: `43/43` unit incl. **N1**, `456` corpus replays, `611/611` conformance, `35/35` sanitizer suite over `336` fuzz streams, `san_hits=0`)
     - `Code Quality (Docs, Format, Tidy, README Build Commands)`: **PASS** (`check_docs.py`, pinned `clang-format 23.1.5`, `clang-tidy-18 --warnings-as-errors='*'` with both widening checks, README `cmake Ninja` + single-command `clang++` & `g++` `-Werror`)
     - `Code Coverage (Linux Clang llvm-cov)`: **PASS** (`13/13` CTest)
     - `Library Consumer (find_package)` (full + `--component takx_mit` MIT-only leak check) & `Library Consumer (FetchContent)` across **Linux x64, macOS ARM64, Windows x64**: **6/6 PASS**
  2. **TAK 2.3.3 Reference Compatibility (`matrix_compat.yml`)** — `https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48190854587` — **SUCCESS (4/4 jobs)**:
     - `Encoder Matrix Shard 0/3`, `1/3`, `2/3` (Linux + Wine): **3/3 PASS** (`810/810`)
     - `Decoder, Loud Stereo & Integrity Matrix (Linux + Wine)`: **PASS** (`270/270` decoder matrix, `48/48` loud stereo, `69/69` `takdecomp_matrix.sh`)
  3. **CodeQL (`codeql.yml`)** — `https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48190857809` — **SUCCESS (1/1 job)** (`Analyze (C++)`)
  - Plus **Scheduled libFuzzer Fuzzing (`fuzz.yml`)** on identical code (`3ce637e`, Run 15): `https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/48176542728` — **SUCCESS (4/4 jobs, `804,509` runs, 0 crashes)**.







