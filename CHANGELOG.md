# Changelog

All notable changes to **TAKX Audio Codec** are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/) and
version numbers correspond to `include/takx/version.hpp` and `CMakeLists.txt`.

## [Unreleased]

## [2.8.0] - 2026-12-18

> **C11 Interface (`include/takx/takx.h`, API v1.0.0), Optional Shared Library & `pkg-config`:** Format (`TKX2`/`TKXC` v2.1), decoders, encoders, `tests/conformance/stream_hashes.json` (`94/94`, `0` overrides across all 7 CI targets), TAK 2.3.3 compatibility mode, and all compressed byte counts across both public corpora (v1 `50,904,000` B PCM, v2 `93,840,000` B PCM) are **unchanged from `2.7.0`**. Tagged-commit coverage and interleaved timing ratios are appended automatically by `.github/workflows/release.yml` from the tagged commit's passing CI runs.

### Fixed (Records & Release Gate)
- Appended a dated correction (`2026-12-18`) to the `v2.7.0` GitHub Release notes documenting which fuzz targets actually ran a campaign in each run (noting that `50301762150` ran on `18fd30e`, not `559883b`, and `5/5` included 4 skipped decoder/IO jobs) and detailing the tagged-commit `50317980216` (`559883b`) mono/stereo counts (`23` stereo at `-p2`, `9` at `-p4`, `17` at `-p4m`, none stereo-seeded at `-p3`).
- Extended `tools/verify_release_notes.py` (used by `.github/workflows/release.yml`, adding `--mode cited` and dry-run `cited_only`) to verify **bare numeric run IDs** as well as `actions/runs/<id>` URLs across `RELEASE_NOTES.md`, `README.md`, `CHANGELOG.md`, and `docs/VERIFICATION.md` (with bulk run preloading and control-character/mojibake checks; self-test expanded `12 -> 20`). Fixed every rejected citation (including removing the bare failed OptimFROG run ID from `README.md:66` and historical `CHANGELOG.md` lines, and adding missing explicit commit SHAs beside historical citations).
- Clarified `README.md` high-preset speed limitation (explicitly labeling the `takc 2.1.0` laptop figures as historical), fuzzing-scope line (active target count and mostly-mono high-preset counts), and C11 interface verification scope (stating tested presets).

### Fixed (Encoder Fuzzing Limits & Stereo/Wide Coverage)
- Investigated why `fuzz_takx_encode` previously raised `-timeout`, `-rss_limit_mb`, and sanitizer optimization (recorded with full probe runs in `docs/VERIFICATION.md`): found no encoder hang or defect (Release finishes 2 full encodes `t=1`+`t=4` + decode in `0.06–1.76 s`; ASan+UBSan+`fuzzer-no-link` adds uniform `35.2x–48.5x` instrumentation overhead, plus `1.72x` `ubuntu-24.04` runner SKU variance), peak RSS `<= 542 MB`, and `-O1` is `0.97x–1.02x` vs `-O2` with identical RSS. Restored `-O1` in `CMakeLists.txt` and `-rss_limit_mb=2048` across all 6 fuzz targets; scoped `-timeout=240` strictly to `fuzz_takx_encode` (leaving `-timeout=10` on the other 5 targets).
- Weighted expanded multi-frame channel selection in `tests/fuzz/fuzz_takx_encode.cpp` (25% mono, 50% stereo, 25% 2–6 ch preserving legacy stereo seeds), reused `compute_base_frame_samples`, aligned `cfg.extra_search = max_comp`, added per-preset 1..6-channel multi-frame exit summaries (`FUZZ_TAKX_ENCODE_CHANNELS_SUMMARY` / `FUZZ_TAKX_ENCODE_STEREO_SUMMARY`), and added 5 stereo/3-ch multi-frame seeds (`25 -> 30` encoder seeds).
- Updated `.github/workflows/fuzz.yml` with a `plan` job (`fromJson` matrix filtering so skipped fuzz targets are never spawned), `min_stereo_multiframe_per_preset` input (sharding `fuzz_takx_encode` across 7 Ubuntu runners / 30 workers when `> 0`; single job for the weekly `120 s` cron), and a `verify-encoder-fuzz` gate backed by `tools/check_fuzz_encode_stats.py` (with `10/10` `--self-test`).

### Added (C11 Interface — Format & Output Bytes Unchanged)
- Added a plain C11 public API in `include/takx/takx.h` (implemented in `src/takx/takx_c.cpp`, own semantic version `TAKX_C_API_VERSION` `1.0.0`, independent of codec release version): callback-based streaming decode (`takx_read_fn` + optional `takx_seek_fn`), metadata/length/MD5/UTF-8 tag inspection, interleaved PCM decoding, sample-accurate seeking, and callback-based lossless encoding (with optional `wave_head`/`wave_tail` and tag writing). All errors are returned as `takx_status` codes; no C++ type or exception crosses the ABI boundary.
- Compiled into the MIT `takx::takx_core` target and added an optional shared library (`-DTAKX_BUILD_SHARED=ON`, `takx::takx` / `libtakx` with hidden default visibility except `TAKX_API`) plus `pkg-config` (`cmake/takx.pc.in` -> `takx.pc`) installed under the MIT `--component takx_mit` component.
- Added `examples/takx_to_wav.c` (compiled as strict C11 in CI across all 7 targets and linked against `libtakx` via `pkg-config` in the Linux `find_package` consumer job), `tests/c_api/test_takx_c.c` (`c_api_self_test`, with `--extra` flag), and `tests/test_c_api.py` (`c_api_cli_parity`, `306` checks verifying seekable/unseekable decode, seeking, invalid-fixture rejection incl. `v2_1_1/invalid`, `takx_to_wav`, and `100` encoded stream/preset pairs byte-identical to `takc` across `-p0`..`-p4m` plus `-p2e`/`-p2m` on all 7 targets).
- Fixed `src/takx/takx_c.cpp` (`takx_encoder_create`) so `max_compression != 0` implies `extra_search` (matching `src/cli/takc_takx.cpp` and documented in `include/takx/takx.h`), resolving a 283-byte divergence on `loud_st.wav -p2m` (`12,284` vs `12,001` B).
- Added a sixth libFuzzer target `fuzz_takx_c_decode` (`tests/fuzz/fuzz_takx_c_decode.cpp`) fuzzing both decode and encode (all 6 sample formats + invalid format, `-p0`..`-p4m`, tags, `wave_head`/`tail`, seekable/unseekable, unknown length, write-fault injection, bit-exact roundtrip decode + seek) through `takx.h`, committed 6 encoder seeds under `tests/fuzz/corpus/takx_c/` (`169` deterministic replays in `fuzz_corpus_replay_takx_c`), and wired it into `.github/workflows/fuzz.yml`.
- Updated `README.md` with C11 API documentation and reworded the format-ecosystem limitation to reflect the shipped C11 API, optional shared library, and `pkg-config` support.
- Made `cmake/takx.pc.in` relocatable (`prefix=${pcfiledir}/../..`, plus `-DTAKX_USE_SHARED` on Windows shared builds) and updated `.github/workflows/release.yml` to build `-DTAKX_BUILD_SHARED=ON`, bundle the MIT SDK (`include/takx/takx.h`, shared/import libraries, `lib/pkgconfig/takx.pc`, and `examples/takx_to_wav.c`) into all 6 release archives, and smoke-test compiling and running `examples/takx_to_wav.c` from each extracted archive against `takc` (`pkg-config` on Linux/macOS without `--define-prefix`; `cl.exe` on Windows).
- Extended `tools/verify_release_notes.py` (`--mode generate`, self-test `20 -> 21`) to automatically include summaries of passing tagged-commit `Scheduled libFuzzer Fuzzing` runs (sharded encoder and non-encoder targets) in generated release notes.

## [2.7.0] - 2026-12-18

> **Encoder Tests & Fuzz Target, Planning Work Counter, Bit-Identical Encoder Speedup, and README Measurement Ordering:** Format (`TKX2`/`TKXC` v2.1), decoders, `tests/conformance/stream_hashes.json` (`94/94`, `0` overrides across all 7 CI targets), TAK 2.3.3 compatibility mode, and all compressed byte counts across both public corpora (v1 `50,904,000` B PCM, v2 `93,840,000` B PCM) are **unchanged from `2.6.0`**. Tagged-commit coverage and interleaved timing ratios are appended automatically by `.github/workflows/release.yml` from the tagged commit's passing CI runs.

### Added (Testing & Fuzzing)
- Added `tests/unit/test_encoder_v260.cpp` with three dedicated unit tests guarding `2.6.0` encoder changes (`encoder_v260_p2_rans_planning_recovery`, `encoder_v260_preset_carryover_and_nesting`, and `encoder_v260_8bit_low_sr_frame_cap_and_roundtrip`), verified to fail in CI with the guarded hunks reverted (`ca34a2b`, recorded in `docs/VERIFICATION.md` and `docs/CONFORMANCE.md` `V260-02`).
- Added a fifth libFuzzer target `fuzz_takx_encode` (`tests/fuzz/fuzz_takx_encode.cpp`) selecting `1`–`6` channels, `Int8`/`16`/`24`/`32` or `Float32`, sample rate, preset (`-p0`..`-p4m`), and samples (including multi-frame `>= 2`-frame inputs across every preset `-p0`..`-p4m`), verifying bit-exact decode roundtrip, wire-level `kChunkAudioFrame` count, and 1- vs 4-thread byte-identical encoding, and printing per-preset multi-frame counts at exit; committed 25 deterministic seeds under `tests/fuzz/corpus/takx_encode/` replayed in `ci.yml` (`fuzz_corpus_replay_takx_encode`) and wired the target into `.github/workflows/fuzz.yml`. Note: the initial 600 s/target manual run `50224091230` on `c0b5f4d` (`5/5`, `0` crashes, `0` mismatches, `4,794,588` total runs including `4,622` on `fuzz_takx_encode`) **predates** PR #40's encoder kernel speed-up and used the earlier single-frame `-p2`..`-p4m` caps; see `docs/VERIFICATION.md` for the post-speed-up 30-minute multi-frame acceptance run `50301762150` on PR #42 commit `18fd30e` (`1` active target / `4` skipped under `target_filter`, 10 workers, `0` crashes, `0` mismatches, `0` timeouts, `6,104` inputs / `1,921` multi-frame: `p0=740/3580`, `p1=317/1637`, `p2=261/270`, `p3=205/211`, `p4=240/245`, `p4m=158/161`) and run `50317980216` on the tagged commit `559883b` (`1` active target / `4` skipped, `4,059` inputs / `1,363` multi-frame, predominantly mono at `-p2`+: stereo-seeded lanes contributed `23` at `-p2`, `9` at `-p4`, `17` at `-p4m`, and `-p3` had no stereo-seeded lane; dated correction appended to `v2.7.0` release notes on `2026-12-18`).

### Changed (Encoder Performance & Work Counter — Byte-Identical to `2.6.0`)
- Added `rans_plan_calls` and `rans_plan_ops` to `EncoderWorkCounter` (`include/takx/takx_codec.hpp`), wired via `ScopedEncWork` / `ScopedPlanWork` across `plan_fast_rans16`, `quick_ggd_bytes`, `rank_fast_ggd_shapes`, `estimate_rans_1ctx_q6`, `estimate_rice_q6`, and float-frame residual encoding, printed in `takc` (`| plan: <ops> ops (<calls> calls)`), and parsed in `tools/bench_public.py` (`docs/assets/benchmark_public.json` and `benchmark_public_v2.json` updated solely with these two fields; verified by passing run `50252071632` on `77184c5` to match `v2.6.0` on every compressed byte count, per-track entry, and existing 10 `work` keys).
- Profiled the `2.6.0`-equivalent encoder at `-p3` and `-p4m` on hosted `ubuntu-24.04` via GCC `gprof` (manual run `50224093562` on `c0b5f4d`; `perf_event_paranoid=4` blocked `perf record`), archived under `docs/assets/experiments/profile_260_gprof_50224093562.txt`, and removed the temporary `.github/workflows/profile.yml` workflow.
- Added bit-identical `FastRans16` `kb`-histogram caching (`mod=0` Viterbi DP), `FastRansHist24` multi-shape histogram scoring (`mod=0`/`1`/`2`), cached `par_gain`/`scaled_pe`, and `thread_local` scratch buffers in `include/takx/takx_rans_encode.hpp`.
- Added bit-identical `lpc_fwd_i32_avx2` (even/odd `vmovdqu` + `vpsrlq` 16-output unroll, fused `max_ab`/narrowing pass) and `lpc_fwd_i32_neon` forward LPC kernels, non-FMA `irls_eval_err_f64` / `irls_accum_gram_f64` AVX2 & NEON kernels, an exact `int64_t` fast path (for `|a[j]| <= 2^45`, `Km == 0` skip, with `Int128` overflow fallback) in `try_expand_parcor_levinson`, and precomputed bit-reversal + contiguous stage twiddles + `thread_local` scratch + non-FMA AVX2/NEON butterfly stages in `compute_autocorr_fft` (`src/takx/takx_lpc.cpp`, IRLS reused in `src/takx/takx_decorrelate.cpp`), plus `run_huber_nlms_encode_range` ARM64 NEON kernels (`src/takx/takx_nlms.cpp`), all guarded by scalar parity tests in `tests/unit/test_correctness_and_simd.cpp` (`cpp_unit_tests` `50 -> 54`).

### Changed (Documentation, Records & CI)
- Placed the `takc 2.1.0` (`2026-12-06`, private studio corpus) and `takc 2.2.1` (`2026-12-07`, synthetic/extended corpora) `i5-1135G7` laptop tables under `### Historical measurements` in `README.md`, keeping the CI-reproducible public corpus tables first.
- Hardened `.github/workflows/release.yml` via `tools/verify_release_notes.py`: documents and enforces the four-workflow push gate (`Build & Test`, `TAK 2.3.3 Reference Compatibility`, `CodeQL`, and `Public Corpus Benchmark` on `main`/`master`) plus `Public Corpus Timing Ratio`, **fails** rather than omitting any missing or unparseable coverage (`llvm-cov-report`) or timing (`public-corpus-timing-ratio-v1`) figure, and checks that every run ID cited in `RELEASE_NOTES.md`, `CHANGELOG.md` `[<ver>]`, and `README.md` succeeded on a commit whose git tree matches the described ref (with `--mode self-test` run on every dry-run and tag).
- Appended a dated correction (`2026-12-18`) to the `v2.6.0` GitHub Release notes documenting the earlier unannotated replacement (`2026-12-12T19:51:16Z`), authoritative tagged `v2.6.0` (`b887f07`) timing run `49004866483` and coverage run `49000131812`, counted-MAC vs wall-clock distinction, non-increasing preset-ladder wording ("no larger than the preset below"), and all 9 tracks whose best TAK-X size exceeds `2.5.1`'s best preset (explicitly naming `03`, `13`, `15`, and `19`).
- Updated `CONTRIBUTING.md` rule 6 to match all `.github/workflows/bench.yml` trigger paths, replaced strict-monotonicity preset-ladder phrasing with "no larger than the preset below", recorded the scheduled `v2.6.0` fuzz run `49147996280` on `7544181`, PR #27, `7544181`, `V270-01`–`V270-06` in `docs/CONFORMANCE.md`, and the full `Branch Disposition` table in `docs/VERIFICATION.md`.
- Bumped `github/codeql-action/init` and `analyze` together from `4.39.5` to `4.39.7` (PRs #36 and #38, superseding split PRs #28 and #29), grouped `github/codeql-action*` in `.github/dependabot.yml`, and removed the non-existent `ci`/`dependencies` labels from `.github/dependabot.yml`.

## [2.6.0] - 2026-12-12

> **Public Corpus v2, `-p2` Recovery, `3.03x` `-p3` Work Reduction, Monotonic Preset Ladder, 8-bit `11.025 kHz` Fix & Interleaved Timing Ratio Workflow:** Format (`TKX2`/`TKXC` v2.1), decoders, and TAK 2.3.3 compatibility mode are unchanged; `tests/conformance/stream_hashes.json` (`94/94`, `0` `platform_overrides` across all 7 CI targets) was regenerated once cleanly across the 39 synthetic conformance streams.

### Added
- **Public Reproducible Corpus v2 (`tools/public_corpus_v2.json`, `docs/assets/benchmark_public_v2.json`, `.github/workflows/bench.yml`, `README.md`, `tools/check_docs.py`):**
  - Keeps the v1 corpus (`tools/public_corpus.json`, `docs/assets/benchmark_public.json`, README v1 table) untouched for continuity while adding 14 CC0 / Public Domain excerpts across rock, electronic, jazz, solo voice, speech, mono, 8-bit `11.025 kHz`, `5.1` surround (`channel_mask=0x3F`), `32-bit` IEEE float, and `24-bit` `192 kHz` (`20` tracks total, `380.0 s`, `93,840,000` B PCM / `90,000,000` B integer PCM).
  - Extends `tools/bench_public.py` for `.wav`/`.flac`, float32, and `channel_mask` inputs, `"unsupported"` cells for external tools that refuse an input (while requiring TAK-X to pass all 20 tracks bit-identically), README v2 table generation (`--update-readme-v2`), and `tools/check_docs.py` / `bench.yml` drift gating across both `v1` and `v2`.
- **Interleaved Public Corpus timing ratio CI workflow (`.github/workflows/timing.yml`, `tools/bench_timing.py`, Item 10):**
  - Compares candidate builds against the last release (`v2.5.1`) on Public Corpus v1 (`6` tracks, `50,904,000` B PCM, `-tn0`) across `p0..p4m` using AB/BA interleaved median-of-5 runs for both encoding and decoding, asserting deterministic byte counts and bit-exact WAV SHA-256 verification.
  - Measured on tagged `v2.6.0` (`b887f07`, run `49004866483`, archived in `docs/assets/experiments/timing_v260_vs_v251_49004866483.json`, `>1.00x` = `v2.6.0` faster): encode ratios `1.02x` (`-p0`), `0.97x` (`-p1`), `0.96x` (`-p2`), `1.09x` (`-p3`), `0.95x` (`-p4`), `0.98x` (`-p4m`); decode ratios `1.01x`, `1.01x`, `1.00x`, `1.02x`, `1.00x`, `0.97x` (PR #25 `d60a014` run `48980422938` archived in `timing_260_vs_251_48980422938.json`).

### Changed
- **Corpus v2 completion, licence-page audit & `bench.yml` coverage:**
  - Opened and verified each of the 14 new Corpus v2 source pages (`2026-12-12`) and recorded `source_page_url`, exact `license_page_statement`, and `license_checked_date` in `tools/public_corpus_v2.json` (`docs/assets/benchmark_public_v2.json` SHA-256 `e14e8993...`), `tools/bench_public.py` manifest validation, and the `README.md` v2 manifest table (`0` tracks needed replacement).
  - Widened `.github/workflows/bench.yml` `pull_request` paths to cover every directory that can change a benchmark row (`CMakeLists.txt`, `include/{takx,tak_encoder,tak_decoder,tak_io}/**`, `src/{takx,tak_compat,io,cli}/**`, `tools/ci_apt_install.sh`, and existing corpus/bench paths) and enabled `push` runs on `main`/`master`.
  - Updated `README.md` to cite the passing PR #21 v2 benchmark run (`48922248846`) and the `2.5` libFuzzer runs on `main` (`a44e690` `48882358202` and `0637fe2` `48894522336`), and added the missing `PR #21` (`956e4c0`) and `main` merge (`3e7528e`) rows in `docs/VERIFICATION.md`.
- **Encoder search, `-p2` recovery, `-p3` 3x work reduction & monotonic preset ladder (`include/takx/takx_rans_encode.hpp`, `src/takx/`):**
  - **Item 7 (`-p2` recovery, 0-MAC `FastRans16` cost-table planning):** Added `wide_dp` (`-6..+4` center window), full 8-shape GGD scan, cross-segment DP state reuse (`reuse_for`), exact `mod=2` Viterbi DP scoring, neighbor shapes, `-1`-biased `mod=1`, and `{16, 32, 64, 128}` partition checks on `preset >= 2` while preserving `trials == 1`. Corpus v1 `-p2` drops `22,744,180 -> 22,741,653` B (`-2,527` B vs `2.5.1`; `-987` B below `2.4.0`'s `22,742,640` B) and Corpus v2 `-p2` drops `43,736,104 -> 43,732,006` B (`-4,098` B), with `1.0000x` (`+0.00%`) MACs on both corpora and `0` tracks growing.
  - **Item 8 (`-p3` search-cost reduction):** Restored `32,768`-sample frames (`max_dp_sf = 16`) on `-p3` alongside low-rate (`<= 16 kHz -> 8,192`) and `Float32`/`Float64` (`<= 24,576`) frame-length bounds plus `-p3` Huber-NLMS 1/8-prefix keep/warmup tuning (`takx_decorrelate.cpp`) and IRLS/shortlist pruning (`takx_lpc.cpp`, `takx_subframe.cpp`). Shipped `-p3` uses `798.34B` counted MACs on Corpus v1 (**`3.033x`** fewer counted MACs than `2.4.0`'s `2,421.57B`; counted-MAC counter only, excluding `FastRans16` planning work — not a wall-clock speedup; see the `v2.5.1` timing ratios above), shrinks v1 by `-723` B (`-0.0032%`) and v2 by `-21,496` B (`-0.0495%`), and shrinks `-p4m` by `-933` B (`-0.0041%`) on v1 and `-76,267` B (`-0.1756%`) on v2.
  - **Item 9 (Preset ladder ordering & 8-bit `11.025 kHz` fix):** Fixed non-nested frame sizing (`> 96 kHz` `24,576` on `-p3+`, `<= 16 kHz` `8,192` on `-p3+`, `49,152` on `-p4m` with pause-valley, speech-tilt & Burg-16 non-stationary split guards in `choose_adaptive_frame_len`), cross-channel `32c/64c` Stage-2 nesting, `try_diff` raw-spec fallback for `RangeClamp`, competing `{23, 31}` post-FIR taps, covariant IRLS pass-1/pass-2 comparison, and `-p4m` stereo/NLMS nesting. On every track across Corpus v1 (`0/6` violations) and Corpus v2 (`0/20` violations), each preset is no larger than the preset below (`p0 >= p1 >= p2 >= p3 >= p4 >= p4m`, equal sizes allowed), while `-p4m` MACs fall to `0.964x` (`3,372.20B` vs `3,498.58B`) on v1 and `0.956x` (`6,084.41B` vs `6,366.41B`) on v2. Track 17 (`8-bit 11.025 kHz`, where `2.5.1` used unscaled `3.0–4.5 s` frames vs Reference TAK's `250 ms` = `2,756`-sample frames) shrinks from `80,463` B (`36.49%`) to `73,209` B (`33.20%`), beating Reference TAK `2.3.3 -p4m` (`74,610` B, `33.84%`) by `-1,401` B.
  - **Per-track growth vs `2.5.1` (Corpus v2; `0` tracks grew at `-p0`, `-p1`, or `-p2`):** `-p3` grew on 8 tracks (`01_chopin` `+2,271`, `03_chopin` `+371`, `05_beethoven` `+632`, `08_streakin_healys` `+1,221`, `09_togos` `+38`, `13_courtney_odom` `+520`, `15_proverbs2` `+5,627`, `19_amsterdam_tram` `+1,616` B); `-p4` grew on 4 tracks (`06_bach` `+398`, `08_streakin_healys` `+752`, `10_autocad` `+1,357`, `19_amsterdam_tram` `+6,164` B); `-p4m` grew on 7 tracks (`02_chopin` `+178`, `03_chopin` `+1,340`, `06_bach` `+745`, `07_pat_foley` `+1,845`, `12_thomas_park` `+280`, `13_courtney_odom` `+1`, `14_morgan` `+134` B). Comparing each track's **best** TAK-X size (`min(-p0..-p4m)`) against `2.5.1`'s best preset, 9 tracks are larger in `2.6.0` (all at `-p4m`): the 7 `-p4m` tracks above plus `15_proverbs2_speech_24b_44k` (`1,871,661` B at `2.5.1 -p3` -> `1,872,785` B at `2.6.0 -p4m`, `+1,124` B) and `19_amsterdam_tram_float32_48k` (`2,003,533` B at `2.5.1 -p4` -> `2,008,639` B at `2.6.0 -p4m`, `+5,106` B). Across individual v2 tracks, `Monkey's Audio -c5000`/`-c4000` still beats TAK-X `-p4m` on `07_pat_foley` (`1,220,148`/`1,222,544` vs `1,226,416` B), and our TAK 2.3.3 compat `-p4m` beats TAK-X `-p4m` on `08_streakin_healys` (`2,218,454` vs `2,249,662` B) and `15_proverbs2` (`1,852,711` vs `1,872,785` B).
  - **CI monotonicity gate (`tools/bench_public.py`, `tools/check_docs.py`, `.github/workflows/bench.yml`):** Added `--check-monotonic` and automatic ordering enforcement (fails on `2.5.1` JSONs with `2` v1 / `11` v2 violations; passes `0`/`0` on `2.6.0`).
  - **Single `stream_hashes.json` regeneration (`tests/conformance/stream_hashes.json`):** Regenerated once across 39 pinned streams (`94/94` checks, `0` `platform_overrides`): 24 unchanged, 15 updated (`371,511 -> 372,906` B, `+1,395` B total). Format (`TKX2`/`TKXC` v2.1) and decoders are unchanged.

## [2.5.1] - 2026-12-12

> **Maintenance Release — Corrected Records, Live `2.5.0` Fuzzing Verification, Hardened CI `apt` Installs & Benchmark Drift Gate:** No codec, bitstream (`TKX2`/`TKXC` v2.1), decoder, or encoder changes; `tests/conformance/stream_hashes.json` (`94/94`, `0` overrides) and `docs/assets/benchmark_public.json` (`9a49327d...`) are byte-identical to `2.5.0`.

### Fixed (Records & Evidence)
- Corrected hosted-runner ARM64 decode speedups across `2.4.0` release notes, `CHANGELOG.md`, `docs/EXPERIMENTS.md`, and `docs/CONFORMANCE.md` (`V240-04`) to quote the tagged `v2.4.0` (`dcdb0a9`) run `48745916637` (`2.37x` s16 / `2.14x` s24) and name all three runs (`77818d3` `48737845953` `3.02x`/`2.64x`, `dcdb0a9` `48745916637` `2.37x`/`2.14x`, `2b618dd` `48835022299` `2.40x`/`2.17x`), with dated corrections on both `v2.4.0` and `v2.5.0` GitHub Release notes.
- Stated shipped `2.5.0` vs `2.4.0` threshold misses (`-p3` work `2.242x < 3.0x`; `-p4m` size `-0.0946%` vs `0.10%`) and `-p2` growth (`+1,540` B, `22,742,640 -> 22,744,180` B); corrected `docs/EXPERIMENTS.md` Item 9.1 `-p2` baseline (`22,742,640` B), `2bc0aa6` stalled-`apt` cause (`1,136 s`), and `2.5.0` decoder/fuzz phrasing.
- Added failed/cancelled `docs/VERIFICATION.md` ledger rows for `3028380` and `838d64b` (see `docs/VERIFICATION.md` for those failed run IDs), updated `README.md` & `docs/assets/coverage_summary.json` to `v2.5.0` (`48835022299`, `90.17%` lines, `95.32%` functions, `87.63%` regions, `78.28%` branches), and archived five expiring CI experiment JSONs under `docs/assets/experiments/`.

### Verification, Fuzzing & CI Hardening
- Executed live libFuzzer fuzzing on `2.5.0` (`a44e690`, `48882358202`: `1,834,874` runs, `0` crashes) and updated `.github/workflows/fuzz.yml` to enable `-print_coverage=1` and verify `--recover` / `SeekTable` resync branch coverage in `src/takx/takx_decode.cpp` via `llvm-cov`; authoritative `main` `0637fe2` run `48894522336` completed `1,905,830` runs (`120 s`/target, `0` crashes) with positive hits on all four recovery landmarks (`1.76k`/`14`/`65`/`4`).
- Added shared `tools/ci_apt_install.sh` (retries, timeouts, IPv4, `--no-install-recommends`, preinstalled-package skip) across all six workflows (`apt` steps reduced to `0–59 s`) and restored `build-and-test` (`30` min) and `tak233-encoder-matrix` (`25` min) timeouts after three consecutive post-hardening runs (`fc9e472` `48897366484`/`48897366392`, `141ba14` `48900329347`/`48900329355`, `8eab04e` `48902624955`/`48902624851`) finished within `15.40` and `11.92` min.
- Added `tools/bench_public.py --compare` drift gate and `pull_request` trigger on `src/takx/**` and `include/takx/**` in `.github/workflows/bench.yml` (verified matching `9a49327d...` on `8eab04e` in `48902624979`).

## [2.5.0] - 2026-12-11

> **Public Reproducible Benchmark, Faster Encoder Search, Bidirectional NLMS Cascade & Damaged-File Recovery:** The TAK-X bitstream format (`TKX2`/`TKXC` v2.1), the TAK 2.3.3 decoder/encoder, and normal (non-`--recover`) TAK-X decode output are unchanged; the TAK-X decoder adds opt-in `--recover` damaged-stream recovery. TAK-X `-p1+` outputs remain byte-identical across all 7 CI targets with zero `platform_overrides` (`stream_hashes.json`: 39 entries / 94 checks regenerated once cleanly from `2.4.0`). No format revision (`2.2` / `2.6.0`) is needed: all five format 2.2 oracle experiments failed their improvement thresholds on the public corpus and are archived in `docs/EXPERIMENTS.md` and `docs/assets/experiments/oracle_v22_report_48759315790.json`.

### Added
- **Public reproducible CI benchmark (`.github/workflows/bench.yml`, `tools/public_corpus.json`, `tools/bench_public.py`):**
  - Measures 6 × 30 s CC0 / Public Domain Mark 1.0 recordings (`180.0 s`, `50,904,000` B PCM, 16-bit & 24-bit, `44.1`–`96 kHz`), SHA-256 verifying every source FLAC, extracted WAV excerpt, and comparison codec (`FLAC 1.5.0`, `WavPack 5.9.0 --no-threads`, `Monkey's Audio 13.51`, `Reference TAK 2.3.3` via Wine, and `HALAC 1.9.9` via Wine), and verifying bit-exact PCM identity on every output.
  - Excludes **MPEG-4 ALS RM23** (ISO/IEC 14496-5 non-conforming licence clause) and **OptimFROG 5.100** (`losslessaudio.org/License.php` direct-link restriction; see `docs/VERIFICATION.md` Decision 10).
  - Two independent CI runs on `d8968d7` (`48799664249` & `48799690000`) produce byte-identical `docs/assets/benchmark_public.json` (SHA-256 `9a49327d04d4807f73a129af68c2a655e61ada44de9e569bfe348b212c3fb554`), rendered into `README.md` and drift-checked by `tools/check_docs.py`.
- **Damaged-file recovery (`takc --recover`, PR #10 `bf652c7`):**
  - Skips frames whose CRC fails (and resyncs via `SeekTable`), writes silence for lost samples, reports lost sample/time ranges to `stderr`, and exits with code `2` on partial recovery (`0` when undamaged). Verified via unit tests, byte-flip integration tests (`tests/test_takx.py` `99/99`), and deterministic corpus seed replay of `fuzz_takx_decode` (no live libFuzzer run has executed on `2.5.0` yet).
- **Deterministic encoder work counter:** Reports `EncoderWorkCounter` multiply-accumulates and candidate evaluations on `takc`'s default (non-quiet) TAK-X encode summary line (`Encode work: ... MACs (...) | candidates: ...`) to quantify search reductions deterministically across platforms.

### Changed & Compression Results
- **Cheaper deterministic encoder search (Item 5, `5a6b9a8`, CI `48797213792` vs `2.4.0` baseline `7aa4e07` `48778906455`, archived in `docs/assets/experiments/bench_item5_v16_48797213792.json` & `bench_240_work_baseline_48778906455.json`):**
  - Added exact causal 1/8-prefix Huber-NLMS candidate racing (dropping the worse half without restart), fixed-point `cost_q6` single-winner rANS selection (`include/takx/takx_rans_encode.hpp`), deterministic radix-2 real-FFT exact autocorrelation (`compute_autocorr_fft` in `src/takx/takx_lpc.cpp`), per-frame exact `ChannelPlanCache` + `SubframeFitCache`, and pruned PARCOR polish.
  - Standalone public-corpus work reduction (before combining with Item 6):
    - `-p3`: `2,421.57B -> 761.80B` MACs (`3.179x` fewer MACs), size `22,648,461 -> 22,651,771` B (`+0.0146%`).
    - `-p4m`: `10,858.03B -> 2,955.32B` MACs (`3.674x` fewer MACs), size `22,553,853 -> 22,557,640` B (`+0.0168%`).
- **Bidirectional long-to-short NLMS cascade (Item 6, `8851ba3`, CI `48778914257`, archived in `docs/assets/experiments/bench_item6_long_short_48778914257.json`):**
  - Evaluates long-to-short (`256/512 -> 64/128 -> 16/32`) alongside short-to-long NLMS cascades.
  - Standalone public-corpus shrinkage (before combining with Item 5): `-p3` `22,648,461 -> 22,573,267` B (`-0.3320%`); `-p4m` `22,553,853 -> 22,527,396` B (`-0.1173%`).
- **Combined `2.5.0` shipped public-corpus results vs `2.4.0` (tagged `v2.5.0` CI runs `48835032351` & `48842162762`, `docs/assets/benchmark_public.json` vs `docs/assets/experiments/bench_240_full_48772347894.json` & `bench_240_work_baseline_48778906455.json`, `50,904,000` B PCM):**
  - **TAK-X v2.1 `-p4m`**: **`22,532,516` B (`44.26%` PCM)** — `-0.66 pp` vs Reference TAK `2.3.3 -p4m` (`22,867,273` B, `44.92%`), `-1.76 pp` vs `FLAC 1.5.0 -8` (`23,429,677` B, `46.03%`), `-0.57 pp` vs Monkey's Audio `13.51` Insane (`22,821,004` B, `44.83%`); `-0.0946%` smaller (`-21,337` B) and **`3.104x` fewer MACs** (`3,498.58B` vs `10,858.03B`) than `2.4.0` (as shipped, `-0.0946%` is slightly below Item 6's `>= 0.10%` standalone threshold).
  - **TAK-X v2.1 `-p3`**: **`22,576,493` B (`44.35%` PCM)** — `-0.57 pp` vs Reference TAK `-p4m`, `-1.68 pp` vs `FLAC -8`; `-0.3178%` smaller (`-71,968` B) and **`2.242x` fewer MACs** (`1,080.31B` vs `2,421.57B`) than `2.4.0` (as shipped with both cascades evaluated, `2.242x` is below Item 5's `>= 3.0x` standalone target).
  - **TAK-X v2.1 `-p2` (`+1,540` B regression):** `22,744,180` B (`44.68%` PCM), **`+1,540` B (`+0.0068%`) larger** than `2.4.0` (`22,742,640` B on `c6e003a` in `48772347894`); **`-p4`**: `22,558,154` B (`44.32%`, `-22,744` B vs `2.4.0`); **`-p1`**: `22,983,885` B (`45.15%`, `-9,654` B vs `2.4.0`); **`-p0`**: `27,196,172` B (`53.43%`, `+0` B).
  - **Comparison codecs (`50,904,000` B PCM):** Monkey's Audio `13.51` Extra High (`-c4000`) `22,850,956` B (`44.89%`), `HALAC 1.9.9 -6` `23,092,859` B (`45.37%`), `Reference TAK 2.3.3 -p2` `23,195,553` B (`45.57%`), `WavPack 5.9.0 -hhx4` `23,377,048` B (`45.92%`), `FLAC 1.5.0 -8pe` `23,409,981` B (`45.99%`), `WavPack 5.9.0 -hh` `24,568,414` B (`48.26%`), `HALAC 1.9.9 -0` `26,029,298` B (`51.13%`).
- **Stream-hash manifest regeneration (`tests/conformance/stream_hashes.json`, `2.4.0 -> 2.5.0`):** Single regeneration across all 39 pinned streams (94 checks, 0 `platform_overrides`): 15 unchanged (all 9 TAK 2.3.3 entries, all 4 TAK-X `-p0` entries, `takx/int8_mono/p1`, and the hybrid `.takxc` sidecar), 24 TAK-X `-p1+` streams updated (`368,773 -> 371,511` B total across the 39 synthetic manifest streams, verified identical across all 7 CI targets on `2bc0aa6` in `48808196229`).

## [2.4.0] - 2026-12-11

> **AArch64 NEON TAK-X Decode Release:** Encoded `.takx`/`.tak` streams and decoded PCM outputs are **unchanged and bit-identical** to `2.3.0` (`stream_hashes.json` unchanged, `94/94` checks passing on all 7 CI targets with `0` platform overrides; `611/611` conformance checks passing with NEON and `TAKX_DISABLE_SIMD=1`). Format (`TKX2`/`TKXC`) is unchanged.

### Added
- **Bit-identical AArch64 NEON decode and PCM packing kernels:**
  - TAK-X LPC synthesis (`lpc_inv_i16_neon`, `lpc_inv_i32_neon` in `src/takx/takx_lpc.cpp`, dispatched from `src/takx/takx_subframe.cpp`) and forward LPC residual (`lpc_fwd_i16_neon`).
  - TAK-X decorrelation FIR (`apply_edge_fir_body_neon` in `src/takx/takx_decorrelate.cpp`, encode and decode).
  - TAK-X legacy 64-tap NLMS decode (`run_nlms_decode_neon`) and Cascaded Block-Tiled Q15 Huber-NLMS (`run_huber_nlms_neon_16_b1`, `run_huber_nlms_neon_core` in `src/takx/takx_nlms.cpp`, `B in {1, 4, 8}`, temporal `16..512` and cross-channel `32/64` taps, encode and decode).
  - Little-endian PCM packing on ARM64: TAK-X `Int16` mono/stereo, `Int24` stereo, `Int32` stereo (`src/takx/takx_codec.cpp`), plus TAK 2.3.3 `pack_mono_i16_neon` / `pack_stereo_i16_neon` (`include/tak_decoder/simd_dot.hpp`).
- **ARM64 parity tests & CI benchmark tooling:** Added differential NEON-vs-scalar parity tests in `tests/unit/test_correctness_and_simd.cpp` (conformance streams + random inputs), `TAKX_DISABLE_SIMD=1` scalar parity checks (`test_conformance.py` `611/611` and `test_takx.py` `78/78`) on both `ubuntu-24.04-arm` and `macos-15` in `.github/workflows/ci.yml`, and `tools/bench_arm64_decode.py`.

### Performance (Hosted-Runner ARM64 Decode Measurement)
- **GitHub-hosted ARM64 runner decode speedup (`ubuntu-24.04-arm`, GCC, `tools/bench_arm64_decode.py`, single-threaded `-tn1`, median of 5 interleaved scalar vs NEON runs on the same file and preset, bit-exact decoded SHA-256; authoritative tagged `v2.4.0` `dcdb0a9` Build & Test run `48745916637`, job `149849352060`):**
  - `30.0 s` 16-bit 44.1 kHz stereo TAK-X `-p2`: scalar **`262.36 ms` (`114.35x` RT)** → NEON **`110.61 ms` (`271.22x` RT)** (**`2.37x` faster**; runs `[271.26, 262.36, 262.07, 262.4, 262.22]` ms vs `[116.84, 110.4, 110.63, 110.41, 110.61]` ms).
  - `15.0 s` 24-bit 44.1 kHz stereo TAK-X `-p2`: scalar **`142.36 ms` (`105.37x` RT)** → NEON **`66.55 ms` (`225.41x` RT)** (**`2.14x` faster**; runs `[142.85, 145.73, 141.95, 142.36, 141.94]` ms vs `[66.74, 66.55, 66.44, 66.84, 66.18]` ms).
  - All three hosted-runner measurements across `2.4.0`–`2.5.0`: PR #8 `77818d3` (`48737845953`, `3.02x` s16 / `2.64x` s24 — highest of the three, previously quoted in error), `v2.4.0` tag `dcdb0a9` (`48745916637`, `2.37x` s16 / `2.14x` s24), and `v2.5.0` tag `2b618dd` (`48835022299`, `2.40x` s16 / `2.17x` s24).

## [2.3.0] - 2026-12-10

> **Cross-Platform Byte-Identical TAK-X Encoder Release:** TAK-X output bytes differ from `2.2.x` for some high presets (`-p2`+ and hybrid `-lossy3`) after eliminating platform-dependent `libm` transcendentals, FMA contractions, and unstable `std::sort` permutations on the encoder path. The TAK-X bitstream format (`TKX2`/`TKXC`) and all decoders (plus the TAK 2.3.3 compatibility encoder under `src/tak_compat/`) are unchanged, and every supported CI platform/compiler target now produces byte-identical files with zero `platform_overrides`.

### Changed
- **Deterministic cross-platform TAK-X encoder math (`include/takx/det_math.hpp`, `src/takx/`, `include/takx/takx_rans_*.hpp`):** Replaced all `libm` transcendental calls (`cos`, `sin`, `atan`, `log`, `log2`, `log10`, `exp`, `exp2`, `pow`) and `std::complex` on the TAK-X encoder path with deterministic IEEE-754 double + integer bit-manipulation math (`takx::det::*`); verified zero `libm` transcendentals exist on any decoder path.
- **Bit-identical SIMD double kernels & FP contraction control (`include/takx/simd_primitives.hpp`, `CMakeLists.txt`):** Removed FMA contraction from TAK-X AVX2/NEON double autocorrelation and Burg kernels (`autocorr_range_d_*`, `burg_dot_d_*`, `burg_update_d_*`) and matched scalar summation order (`hsum_pd_256_ordered`); enforced `-ffp-contract=off` (Clang/GCC) and `/fp:precise` (MSVC) with a new unit test (`det_math_accuracy_and_simd_double_bit_identity`) asserting `0`-ULP equality (`std::bit_cast<uint64_t>`) between SIMD and scalar double kernels.
- **Deterministic tie-breaking (`src/takx/`):** Replaced all unstable `std::sort` and `std::partial_sort` calls across `takx_lpc.cpp`, `takx_nlms.cpp`, `takx_decorrelate.cpp`, `takx_predictor.cpp`, and `takx_subframe.cpp` with `std::stable_sort` and explicit total-order index tie-breakers (eliminating MSVC `msvcprt`, GCC/Clang `libstdc++`, and macOS `libc++` permutation divergence on equal-magnitude PARCOR tail taps and candidate scores).
- **Zero-override stream-hash manifest (`tests/conformance/stream_hashes.json`, `tests/test_stream_hashes.py`):** Upgraded to schema v3 (39 pinned SHA-256 hashes incl. `-pMax` and hybrid `-lossy3`, 94 executed checks incl. `default SIMD == scalar` and thread determinism) regenerated once on Linux with zero per-OS `platform_overrides` and failing immediately if any override appears; all 7 CI targets (`Linux x64 GCC/Clang`, `Linux ARM64`, `Linux x86 -m32`, `macOS ARM64`, `Windows x64/x86 MSVC`) match bit-for-bit.
- **Before/after compression comparison (`v2.2.2` vs `2.3.0`, `SIMD == scalar` 0 mismatches):**
  - 18-file synthetic regression set (`3,730,860` B PCM): `-p0` `500,959 -> 500,959` B (`+0` B), `-p1` `267,576 -> 267,576` B (`+0` B), `-p2` `262,629 -> 262,629` B (`+0` B), `-p3` `216,020 -> 216,012` B (`-8` B, `-0.0037%`), `-p4` `225,892 -> 225,891` B (`-1` B, `-0.0004%`), `-p4m` `178,785 -> 179,624` B (`+839` B, `+0.4693%`).
  - 21 decoded non-hybrid conformance streams: `-p2` `176,945 -> 176,945` B (`+0` B), `-p4m` `173,615 -> 173,607` B (`-8` B, `-0.0046%`).
  - Single file above `0.1%` threshold: `44100_2ch_24b_long.wav -p4m` (`30,148 -> 30,987` B, `+839` B / `+2.78%` of compressed stream, `+0.063 pp` of its `1,323,000` B PCM, `2.28% -> 2.34%`). On this 5.0 s 24-bit 1 kHz sine wave, deterministic ascending-index tie-breaking in `polish_parcor_codes` (`src/takx/takx_lpc.cpp`) selects a different equal-magnitude tail-tap polish order than MSVC's unstable `std::sort`, changing Frame 2 tail PARCOR codes by 2 LSBs and shifting its post-NLMS sparse residual from `45,225` to `44,350` exact-zero samples out of `49,152`.

### Fixed & Verification Hygiene
- **CI math, sort & license hygiene (`tools/check_docs.py`):** Added automated checks failing on any new `libm` transcendental (`check_takx_no_libm_transcendentals`), unstable sort (`check_takx_no_unstable_sort`), `platform_overrides` (`check_stream_hashes_no_overrides`), or fuzz-harness SPDX mismatch (`check_fuzz_harness_licenses`).
- **Ledger, docs & workflows (`docs/CONFORMANCE.md`, `README.md`, `.github/workflows/`):** Closed `D20` and `A3-03` as `verified` citing `v2.2.2` release run `48201715919`; aligned `README.md` with the verified CI record (removed `"reproducible benchmarks"`, noted `fuzz.yml` schedule + run, split `tests/fuzz/fuzz_tak_decode.cpp` under LGPL-2.1-or-later and MIT harnesses under MIT, preserved `takc 2.1.0`/`2.2.1` laptop benchmark tables); set artifact retention caps (`<= 14` days) and automatic exact CI run URL citations in `.github/workflows/release.yml`.

## [2.2.2] - 2026-12-08

> **CI Verification & Multi-Platform Release Note:** GitHub Actions CI resumed on standard free GitHub-hosted runners (`ubuntu-24.04`, `ubuntu-24.04-arm`, `macos-15`, `windows-2022`). Version `2.2.2` fixes every cross-platform issue uncovered by the first independent CI baseline on `v2.2.1` (`e8c787a`), adds the recorded Linux Itanium-ABI ASan Rule 15 revert check for `N1`, verifies all 7 platform/compiler targets, ASan+UBSan, CodeQL, Reference Compatibility (Linux + Wine), libFuzzer, `llvm-cov`, and Linux/macOS/Windows consumer jobs in CI, and ships prebuilt archives for all 6 platforms (Linux x64/ARM64/x86, macOS ARM64, Windows x64/x86) plus `SHA256SUMS.txt` and build-provenance attestations via `.github/workflows/release.yml`.

### Fixed
- **Linux Clang portability (`include/tak_decoder/simd_dot.hpp`):** Included `<cstddef>` and qualified `std::ptrdiff_t` on lines 444 and 468, restoring Linux Clang Release, ASan+UBSan, `llvm-cov`, and `clang-tidy-18` builds.
- **`clang-tidy-18` narrowing warning (`src/io/pcm_containers.cpp`):** Replaced `: 0` with `: int16_t{0}` on lines 603 and 605 so `bugprone-narrowing-conversions` passes cleanly under both `clang-tidy-18` (Linux CI) and `clang-tidy 23` (Windows).
- **Windows CI UTF-8 stdout (`tests/test_tak_compat_extended.py`):** Reconfigured `sys.stdout` and `sys.stderr` to UTF-8 (`errors="replace"`) so printing the `café_αβγ_テスト` pass label never raises `UnicodeEncodeError` under piped `cp1252` on Windows CI runners.
- **Wine path translation (`tests/takdecomp_matrix.sh`):** Wrapped the `-st` (`TKST`) and `-lossy3` paths passed to `run_ref` with `$(ref_path ...)`, passing `69/69` checks under Linux + Wine.
- **Scheduled libFuzzer workflow (`.github/workflows/fuzz.yml`):** Fixed the pinned `actions/upload-artifact` commit SHA to `cf430e030ddbb5b0abf93d22962f4752f3646cd9` (`v7.0.2`), enabling all 4 libFuzzer targets (`fuzz_takx_decode`, `fuzz_takxc_decode`, `fuzz_tak_decode`, `fuzz_io_containers`) to compile with `-fsanitize=fuzzer-no-link` and fuzz cleanly in CI.

### Changed
- **Cross-platform `libm` stream-hash manifest (`tests/conformance/stream_hashes.json`, `tests/test_stream_hashes.py`):** Upgraded to schema v2 keeping `37/37` exact pinned SHA-256 + byte-size checks across every platform: `21/37` entries (all 9 TAK 2.3.3 presets and 12 lower TAK-X presets) match bit-for-bit across Windows UCRT, Linux glibc (`x64` GCC/Clang, `ARM64` GCC, `x86 -m32` GCC), and macOS ARM64 Apple `libSystem`; the high-preset TAK-X entries where `libm` `std::cos`/`std::log2` 0.5-ULP tie-breaks differ carry exact per-OS `platform_overrides` (`15` Linux glibc, `12` Darwin libSystem).
- **Verification & documentation:** Recorded Linux Itanium-ABI GCC `15.2.0` ASan Rule 15 revert proof for `N1` (`stack-use-after-scope` in `~OutputGuard`) and all CI runs in `docs/VERIFICATION.md`, updated `docs/assets/coverage_summary.json` and `README.md` from the Linux CI `llvm-cov` report (`89.58%` lines / `94.88%` functions / `87.27%` regions / `78.05%` branches), promoted `N1` and verified CI workflow rows in `docs/CONFORMANCE.md`, and updated `docs/REPOSITORY_SETTINGS.md` with exact live GitHub check-run context names.

## [2.2.1] - 2026-12-07

> **Release & Verification Note:** Tag `v2.2.0` (`4d1a96f`) was pushed while GitHub Actions CI was disabled and without a recorded verification run on the tagged commit; `v2.2.0` is left untouched and unpublished. `2.2.1` resolves all review findings on branch `fix/2.2.1` and is built and verified locally on Windows (`i5-1135G7`, Clang 23.1.6 Release & ASan+UBSan, MSVC 19.51 x64 & 32-bit x86, pinned Reference `Takc.exe` 2.3.3, `clang-tidy`, `llvm-cov`) without GitHub Actions CI; every recorded clean-tree run is logged in `docs/VERIFICATION.md`.

### Security
- **Stack use-after-scope UB fix (`N1`):** Fixed cleanup guard lifetime in `TakxCodec::decode_file` (`src/takx/takx_decode.cpp`), `TakxCodec::encode_file` (`src/takx/takx_encode.cpp`), and `takenc::Encoder::encode_file` (`src/tak_compat/tak_encoder.cpp`) so failure unwinding never calls `close()` on a destroyed `std::ofstream`. Added `file_cleanup_guards_no_use_after_scope_on_failure` unit test.
- **Slab-bounded TAK-X chunk reads (`A1-08`):** Replaced upfront `payload.resize(plen)` allocations across TAK-X chunk reads (`takx_codec.cpp`, `takx_decode.cpp`) with incremental 64 KiB slab reads (`read_chunk_payload`), so truncated headers claiming up to 256 MiB cannot trigger large upfront allocations before hitting EOF.
- **MS-ADPCM signed overflow & FFmpeg parity (`D11` / `N6`):** Promoted MS-ADPCM prediction and adaptation (`src/io/pcm_containers.cpp`) to `int64_t` and aligned the upper `delta` clamp to FFmpeg's `INT_MAX / 768` (`2,796,202`), verified bit-exact against FFmpeg 9.0.2 on crafted `delta = 32767` / `0x88` inputs and under UBSan.
- **Atomic output remainder & regression guard (`D10` / `N2`):** Replaced the fixed `<out>.tmp` temp filename on `.tak` decode (`src/cli/takc_compat_decode.cpp`) with `make_sibling_temp_path` + `atomic_replace_file`, and hardened the TAK `-overwrite` failure regression test to trigger a real mid-stream incomplete-sample abort (`-ihs`) after output creation.
- **32-bit wrap verification (`D9`):** Verified `res_len = 0xFFFFFFFF` and `TKST cnt = 0x40000001` wrap guards in a real 32-bit MSVC Win32 `/W4 /WX` build (plus revert-check confirmation).

### Specification & Compatibility (`D3`, `D4`, `S1`–`S12`)
- **Legacy 64-tap NLMS compatibility break documented (`D3`):** Exact 64-bit energy accumulation `E` remains normative on both AVX2 and scalar decoders (`docs/TAKX_FORMAT.md` §3.5). Streams encoded by `2.0.0` on AVX2 whose legacy 64-tap energy sum wrapped 32 bits now decode to different PCM and fail default MD5 verification; container magic (`TKX2`) is unchanged.
- **Levinson expansion bound raised to `2^48` (`D4`):** Raised `kLevinsonSafetyLimit` from `2^44` to `2^48` across C++, `docs/TAKX_FORMAT.md`, `tests/reference_decoder.py`, and conformance vectors (restoring `2.0.0`–`2.1.1` acceptance of exact `int64_t` intermediates in `(2^44, 2^48]`), guarded by known-answer tests peaking inside `(2^44, 2^48]` and exceeding `2^48`.
- **Specification/code parity (`S1`–`S12`, `D14`):**
  - `S2`/`S3`: `.takxc` `WaveMeta` takes precedence when present (even with `head_len == 0`), falling back to `.takx` `WaveMeta` otherwise; aligned C++, `reference_decoder.py`, and spec §2.3/§6.3.
  - `S4`: Preserved initial RIFF vs RF64 synthesized header width when patching final sample count and documented synthesized WAV/RF64 header layout byte-for-byte in `docs/TAKX_FORMAT.md` §2.3.
  - `S6`/`S7`/`S9`/`S11`: Reconciled sequential vs `--seek` metadata validation wording in spec §§2/2.5; validated later `.takxc` `WaveMeta`/`TagMeta`/`SeekTable` payloads; clarified `gi == 0` `RangeClamp` skip wording; capped cumulative `TagMeta` (`65,536` keys / `64 MiB`) and documented real decoder memory bounds; added §8.0 check precedence.
  - `D14`/`S10`: Checked header-patch write status on `TakxCodec::encode_stream` and documented `SeekTableOffset == 0` as authoritative on non-seekable/stdout streams.
- **Previously unrecorded `4d1a96f` fixes included in `2.2.1`:**
  - `D5`: Fixed TAK 2.3.3 hybrid `FrameEncoder` frame-size mismatch on 8-bit `>65.5 kHz` `-p3+` streams by setting `corr_cfg.frame_size_limit = frame_samples` unconditionally.
  - `D13`: Restored acceptance of 1–7 trailing bytes in native QOA decoding (matching reference `qoa.h`).
  - `D15`: Verified `.takxc` `LossyMD5` during `--seek` whenever `HasMd5` is set or the main footer digest is non-zero.
  - `S1`/`S5`/`S8`/`S12`: Ignored main-stream `WaveMeta` after the first `AudioFrame`, fell back to linear scan on CRC-valid malformed `SeekTable` during `--seek`, verified `CorrFrame` CRC before size `< 12` during `--seek`, and enforced lossy integer sample range checks on hybrid `--seek` (all guarded by unit tests and Rule 15 revert checks).

### Testing, Tooling, CLI & Licensing
- **Baseline byte-identity comparison & FP determinism (`D6`):** Verified a clean `v2.1.1` (`31a6b3b`) build against `fix/2.2.1` byte-for-byte across `88/88` TAK-X streams (all 11 reproducible WAVs × 8 modes incl. `-pMax` and hybrid `.takx`/`.takxc`, both AVX2 and `TAKX_DISABLE_SIMD=1`) and `30/30` TAK 2.3.3 streams (`100%` identical). Added `-ffp-contract=off` (Clang/GCC), `/fp:precise` (MSVC), and `-msse2 -mfpmath=sse` (32-bit x86), and extended `stream_hashes.json` with `-pMax` (`82/82`).
- **Conformance & reference decoder hardening (`D2`, `D7`, `N4`, `N5`, `App2-E1/E2/E6`, `PartB-Ref`):**
  - Protected `tests/conformance/v2_1_1/` from overwrites, renamed the 6 diverging `2.2.x` vectors (`v22_*`), failed if `v2_1_1/` is missing, and exercised `v2.1.1` `.takxc` and `seek_range` in both `test_conformance.py` and `reference_decoder.py`.
  - Dropped the `/` truncation heuristic in `generate_vectors.py`, added spec-defined `RULE_EXPECTED_KEYWORDS` checks, fixed CLI `--seek` so numeric ranges reach `decode_stream` (`R8.27`/`R8.28`), and added 15 invalid vectors covering bundled `R8.69`/`R8.74`/`R8.87`/`R8.92` and Float32/Float64 `R8.77`–`R8.81` conditions (`111` invalid vectors total).
  - Expanded `tests/test_takx.py` `reference_decoder.py` cross-checks across 11 fresh encodes (all formats, RF64, hybrid, seek) and tightened `tests/unit/test_rans.cpp`.
- **Fuzzing infrastructure (`D8`, `N3`, `App2-E7`, `App3-E1/E11`):** Committed 29 regression, container, and concatenated `.takx`+`.takxc` hybrid-pair seeds under `tests/fuzz/corpus/{takx,takxc,tak,io}/`; added `-fsanitize=fuzzer-no-link` on codec libraries when `TAKX_BUILD_FUZZERS=ON`; added CRC-repairing `LLVMFuzzerCustomMutator` to `fuzz_takx_decode.cpp` and `fuzz_takxc_decode.cpp`; added `.takc` mutations, multi-chunk length mutants, and QOA decoded PCM assertion to `test_sanitizers.py` (`35/35`, `336` fuzz streams).
- **CLI, fixtures, static analysis & docs (`D12`, `D17`–`D22`, `A3-08`, `App1-D2`, `App3-B7/B19/C2`):**
  - Updated non-PR workflow concurrency groups to `github.run_id` (`D12`), restored `odd.tak` odd 1-byte WAV footer and `head.tak`/`tail2.tak` 20-sample partial final frames (`D17`), embedded the UTF-8 manifest and wide-argv decoding across MSVC/Clang/MinGW with console code-page restoration (`D19`), removed dead `check_md5` parameter from `do_takx_decode` (`D21`), documented CLI exit codes in `--help`, removed dead legacy NLMS encode branches from `takx_core` (`App1-D2`), and neutralized remaining promotional comments.
  - Re-enabled `bugprone-implicit-widening-of-multiplication-result` and `bugprone-misplaced-widening-cast` in `.clang-tidy` and resolved all findings (`49/49` TUs clean with `--warnings-as-errors='*'`).
  - Committed `docs/REPOSITORY_SETTINGS.md` (`A3-08`), `docs/VERIFICATION.md`, regenerated `docs/assets/benchmark_synthetic.json` and `benchmark_extended.json` directly from `tools/benchmark.py --json` (`App3-C2`), added QOA MIT copyright (`Dominic Szablewski`), fixed `takx_psycho.cpp` provenance (`3a662e8`), and added the `simd_dot.hpp` vs FFmpeg comparison table to `NOTICE`.

## [2.2.0] - 2026-12-07 (tagged `4d1a96f`, left unpublished; superseded by `2.2.1`)

### Security
> **Affected earlier versions:** Container and codec parser issues below affected prior versions where the corresponding module existed (`2.0.0`–`2.1.1` for TAK-X/WAV/AIFF/Wave64/CAF/TAK parsers; `2.1.0`–`2.1.1` or `2.0.0`–`2.1.1` for native FLAC/QOA/FFmpeg bridge introduced in `3a662e8`). See `2.2.1` above for follow-up fixes (`N1`, `A1-08`, `D9`, `D10`, `D11`).

- **Heap over-read in TAK-X `WaveMeta` parsing (main and `.takxc` sidecar):** Replaced wrapping `16ULL + hlen + tlen != plen` checks with overflow-free subtraction (`plen >= 16`, `hlen <= plen - 16`, `tlen == plen - 16 - hlen`).
- **Stack buffer overflow in WAV IMA-ADPCM decoder:** Enforced `1 <= channels <= 32` at `fmt ` chunk parsing across all codec paths before indexing `int16_t sub_s[8][32]`.
- **Heap over-read in RF64 `ds64` chunk reader:** Rejected `ds64` data sizes exceeding remaining input bytes instead of reading past EOF.
- **32-bit pointer wrap in AIFF `SSND` chunk:** Replaced wrapping `8u + offset <= csz` with `csz >= 8u && offset <= csz - 8u`.
- **Unvalidated PCM layouts & G.711 zero-channel division by zero:** Enforced valid `channels >= 1`, supported `bps`, and `block_align == channels * (bps / 8)` across WAV, Wave64, and CAF readers, and rejected unknown Wave64 format tags and zero-channel G.711 streams.
- **Infinite loops (DoS hangs) on untrusted input:** Fixed 64-bit chunk-length wrap in `.takxc` `--seek` skipping (`0xFFFFFFFFFFFFFFF3`) and 64-bit offset wrap in Wave64 chunk walking (`pcm_containers.cpp`).
- **32-bit length wraps across TAK-X and TAK seek-table parsers:** Migrated `takx_predictor.cpp`, `takx_float.cpp`, and `takx_codec.cpp` to `takx::ByteReader` subtraction checks, and replaced multiplication wrap in `include/tak_decoder/seek_index.hpp` with a division check.
- **Unbounded allocation from untrusted headers:** Capped `reserve()` in `native_flac.cpp` (36-bit STREAMINFO `total_samples`) and `native_qoa.cpp` against remaining input and a 64 MiB ceiling.
- **Signed integer overflow UB & safety-limit bypass:** Replaced ~30 `std::abs(v) > kSampleSafetyLimit` checks (which could bypass the limit on `INT64_MIN`) with `takx::exceeds_safety_limit()`, eliminated signed 64-bit overflow in `expand_parcor_levinson` (using portable exact 128-bit arithmetic `Int128`), dense LPC (`takx_subframe.cpp`), native FLAC (`native_flac.cpp`), QOA (`native_qoa.cpp`), and MS-ADPCM (`pcm_containers.cpp`).
- **Windows DLL/binary hijacking in FFmpeg subprocess bridge:** Resolved `ffmpeg.exe` and `ffprobe.exe` exclusively from sanitized `PATH` via `SearchPathW` before passing an explicit application path to `CreateProcessW` (never searching CWD or the application directory).
- Updated `SECURITY.md` with non-absolute scope wording documenting enforced bounds, fuzz targets, and test coverage.

### Added
- **Self-contained TAK-X specification and independent reference decoder:**
  - Published the frozen 7,680-value rANS frequency tables (`kParamGgdFreqs` and `kFastGgdFreqs`) in `docs/takx_rans_tables.json` (SHA-256 `3d63d07019470646fd617daf16174aceff499a23698d7b79bb1b2e030c783e03`), verified against C++ headers by `tools/check_docs.py`.
  - Added an independent pure-Python TAK-X decoder (`tests/reference_decoder.py`) written directly from `docs/TAKX_FORMAT.md` (sharing zero code with `src/`), registered in CTest (`reference_decoder_conformance`) and cross-checked in `tests/test_takx.py`.
- **Expanded conformance vectors, unit tests, and libFuzzer targets:**
  - Expanded `tests/conformance/` to 25 valid feature vectors and 96 invalid vectors covering `R8.1`–`R8.96`, and restored the 16 original `v2.1.1` (`31a6b3b`) vectors byte-identical under `tests/conformance/v2_1_1/`.
  - Expanded `tests/unit/` from 21 to 40 C++20 unit tests, including per-kernel SIMD-vs-scalar differential tests, security regression tests, spec-derived known-answer tests, exhaustive rANS edge tests, and `FrameEncoder` 3-frame round-trip tests.
  - Added 4 libFuzzer targets (`tests/fuzz/fuzz_{takx_decode,takxc_decode,tak_decode,io_containers}.cpp`), portable corpus-replay CTests, scheduled weekly fuzzing workflow (`.github/workflows/fuzz.yml`), and expanded `tests/test_sanitizers.py`.
- **Deterministic stream-hash manifest and extended compatibility tests:**
  - Added `tests/test_stream_hashes.py` and `tests/conformance/stream_hashes.json` pinning deterministic SHA-256 stream hashes (`TAKX_DISABLE_SIMD=1 -tn1`).
  - Added `tests/test_tak_compat_extended.py` covering TAK 2.3.3 `--seek` (`-st` `TKST`, sync-search, and hybrid `.tak`+`.takc`), `-tn1/-tn4/-tn8` thread determinism, all 17 presets (`-p0`..`-p4m`, `-pMax`, `-p5`), CLI options (`--in-format`, `-fsl#`, `-wm46`, `-c=path`, `-noc`, tags, 8/32-bit containers), output atomicity, and UTF-8 non-ASCII filenames.
  - Added `tests/regenerate_ref_fixtures.py` pinning Reference `Takc.exe` 2.3.3 by SHA-256 and regenerating all 11 `tests/fixtures/ref/*.tak` streams from MIT synthetic WAVs.
  - Added `tools/benchmark.py --json <path>` and JSON data files under `docs/assets/`.
  - Added Clang `llvm-cov` coverage job and Linux/macOS/Windows `find_package` (full + MIT-only component) & `FetchContent` jobs to `.github/workflows/ci.yml`.
  - Added living conformance ledger `docs/CONFORMANCE.md`.

### Specification Clarifications (`docs/TAKX_FORMAT.md` & `docs/TAK_FORMAT.md`)
- Exported both rANS frequency tables to `docs/takx_rans_tables.json` and specified cumulative sum ordering and Mode 4 row `(3,15)` slots `4076..4095` `(sym=0, freq=1, bias=0)`.
- Unified per-sample scale index naming (`base_scale` / `scale` / `lut_idx`) and explicit `[shape][lut_idx]` indexing.
- Documented the `.takxc` container layout (`WaveMeta`, `SeekTable`, chunk order, caps, zero header digests when unseekable, unknown chunk rejection).
- Specified exact 64-bit legacy NLMS energy `E`, truncating signed division, exact 128-bit `expand_parcor_levinson` (with `2^44` tap bound in `2.2.0`, subsequently raised to `2^48` in `2.2.1`), IEEE-754 round-to-nearest-even float conventions, modular `u32`/`u64` casts, trailing-byte behavior, MD5 verification rules, frame CRC-before-header check order, `--seek` fallback semantics, in-flight decoder memory bound, and numbered rejection checklist `R8.1`–`R8.96`.
- Added "Extensions Written by This Implementation" (`TKST` `0x02` seek table, 43-byte `TAKC` wrapper, `-lossy`, encoder limits `1..6` ch / `6..192` kHz, and `Takc.exe` 2.3.3 behavior) to `docs/TAK_FORMAT.md` and fixed mode count wording ("50 coding modes plus mode 0").

### Changed
- **MIT / LGPL boundary and CMake component install split:**
  - Restored `SPDX-License-Identifier: LGPL-2.1-or-later` on `include/tak_decoder/simd_dot.hpp` (containing TAK-specific reconstruction/FIR kernels), extracted MIT generic SIMD helpers into `include/takx/simd_primitives.hpp`, and moved `psycho.hpp` and `worker_pool.hpp` from `include/tak_encoder/` into `include/takx/`.
  - Deduplicated `tak_crc.cpp` across `takdec_core`/`takenc_core`, split CMake install rules into `--component takx_mit` (installing only MIT libraries, MIT headers, `LICENSE`, and `NOTICE`) and `--component takx_compat`, and added a licensing evidence table, QOA table attribution, fixture provenance, and LGPL-2.1 §6 compliance statement to `NOTICE`.
  - Added missing copyright lines to 22 files and enforced SPDX + Copyright + MIT directory purity in `tools/check_docs.py`.
- **Modularization & code quality:**
  - Wired `takenc::FrameEncoder` directly into `encode_stream_impl` (removing duplicate frame-writing code, slicing oversized channel buffers, and rejecting short non-last frames).
  - Performed a content-preserving split of `include/takx/takx_rans.hpp` (into `takx_bitstream.hpp`, `takx_rans_models.hpp`, `takx_rans_encode.hpp`, `takx_rans_decode.hpp` + umbrella), `src/tak_compat/tak_encoder.cpp` (into `tak_encoder.cpp`, `tak_encoder_payload.cpp`, `tak_encoder_frame.cpp`), and `src/takx/takx_codec.cpp` (into `takx_codec.cpp`, `takx_encode.cpp`, `takx_decode.cpp`).
  - Added `-DTAKX_WERROR=ON` (`-Werror` / `/WX`), `-DTAKX_REQUIRE_PYTHON=ON`, `.gitattributes` (enforcing LF across all text files), and hardened CI workflows (least-privilege permissions, concurrency, timeouts, pinned Chocolatey FFmpeg `9.0.2`, 3-shard `matrix_compat.yml`, SLSA build-provenance attestations and release pre-flight gates in `release.yml`).
  - Shortened `README.md` intro to under 90 words, added Release & CodeQL badges, completed CLI options & exit codes documentation, and fixed stale `tools/trace_bits.py` path in `include/tak_decoder/trace.hpp`.

### Fixed
- **AVX2 vs scalar parity:** Made AVX2 legacy NLMS energy `E` accumulate in exact 64 bits matching scalar C++20 (see `2.2.1` compatibility note on `2.0.0` AVX2 legacy streams), and added runtime/environment `TAKX_DISABLE_SIMD=1` dispatch control.
- **Codec & container correctness:** Fixed Golomb-Rice `q == 4096` acceptance, removed silently truncating `decode_residuals_i32` and dead `"TKX1"` magic acceptance, enforced encoder `SeekTable` (`11,184,808`) and `WaveMeta` (`256 MiB`) caps, set `ExactFile` only when WAV head and tail are stored, fixed `--seek` chunk/CRC/continuity validation and stream-state reset on fallback, preserved write errors on flush, enabled default PCM MD5 verification on full `.takx` `-d`/`-t` (making `-md5` a no-op on `.takx` decode/test while `.tak -t` retains `Takc.exe` `-md5` semantics), and eliminated GCC `-Warray-bounds` warning in `seek_index.hpp`.
- **CLI, Windows & output safety:**
  - Rejected non-TAK output extensions in encode mode unless `-tak`/`-x` is explicit, returned exit code `1` on declined or non-interactive overwrite prompts, fixed `takc --seek=... in.tak out.takx`, aligned `.takx -> .tak` pre-check to `1..6 ch` / `6..192 kHz`, unified `-tn` (`1..64`) and `--max-decode-taps` (`0` or `4..256`), printed APEv2 tags in `takc -fi *.tak`, removed stale `verify_lossy_encoded` declaration, added Windows UTF-8 CLI support (`src/cli/takc_utf8.manifest`), converted between integer and float in `write_raw_stream`, required `--raw` on raw `.ulaw`/`.alaw` inputs, and switched output paths to sibling temp-file + atomic rename (completed for `.tak` decode in `2.2.1`).
- **Benchmarks & docs:** Replaced hardcoded `"Unsupported"` / `wv_ok` / `flac_ok` stubs in `tools/benchmark.py --extended` with real codec probing and bit-exact lossless verification, seeded `anoisesrc=seed=42` in `tests/generate_test_wavs.py`, made `tests/test_multiformat.py` log explicit `[SKIP]` counts, and fixed E001 (`25.8%`), E002 (`34.7%`), E004 (`44.1–192 kHz`), E008 (`575 581`, `+7.5%`), E009, and E010 wording/totals in `docs/EXPERIMENTS.md` (enforced by `tools/check_docs.py`).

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

[Unreleased]: https://github.com/mkduncan/TAKX-Audio-Codec/compare/v2.8.0...HEAD
[2.8.0]: https://github.com/mkduncan/TAKX-Audio-Codec/compare/v2.7.0...v2.8.0
[2.7.0]: https://github.com/mkduncan/TAKX-Audio-Codec/compare/v2.6.0...v2.7.0
[2.6.0]: https://github.com/mkduncan/TAKX-Audio-Codec/compare/v2.5.1...v2.6.0
[2.5.1]: https://github.com/mkduncan/TAKX-Audio-Codec/compare/v2.5.0...v2.5.1
[2.5.0]: https://github.com/mkduncan/TAKX-Audio-Codec/compare/v2.4.0...v2.5.0
[2.4.0]: https://github.com/mkduncan/TAKX-Audio-Codec/compare/v2.3.0...v2.4.0
[2.3.0]: https://github.com/mkduncan/TAKX-Audio-Codec/compare/v2.2.2...v2.3.0
[2.2.2]: https://github.com/mkduncan/TAKX-Audio-Codec/compare/v2.2.1...v2.2.2
[2.2.1]: https://github.com/mkduncan/TAKX-Audio-Codec/compare/v2.2.0...v2.2.1
[2.2.0]: https://github.com/mkduncan/TAKX-Audio-Codec/compare/v2.1.1...v2.2.0
[2.1.1]: https://github.com/mkduncan/TAKX-Audio-Codec/compare/v2.1.0...v2.1.1
[2.1.0]: https://github.com/mkduncan/TAKX-Audio-Codec/compare/3a662e8...v2.1.0
[2.0.0]: https://github.com/mkduncan/TAKX-Audio-Codec/commit/3a662e8
