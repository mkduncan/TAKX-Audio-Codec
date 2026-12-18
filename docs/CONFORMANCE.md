# TAKX Audio Codec — 2.2.x–2.6.x Conformance & Hardening Ledger

This ledger tracks every work item across the 2.2.0 / 2.2.1 security, conformance, and hardening programme (Part A §§1–12, Appendices 1–3, and Round 1 / Round 2 review defects `D1`–`D22`, `S1`–`S12`, and `N1`–`N9`), the 2.3.0 cross-platform determinism and release-audit items (`V230-01`–`V230-04`), the 2.4.0 AArch64 NEON decode parity items (`V240-01`–`V240-04`), the 2.5.0 improvement programme (`V250-01`–`V250-05`), and the 2.6.0 improvement programme (`V260-01`–`V260-06`). It is updated in the same commit as every code, test, or specification change.

## Status Legend (Rule 14)

- **`open`**: Not yet implemented or incomplete (partial / defective / missing guard or fix).
- **`implemented`**: Code or test landed on `fix/2.2.1`, awaiting recorded clean-tree run and/or Rule 15 revert check in `docs/VERIFICATION.md`.
- **`verified`**: A recorded run in `docs/VERIFICATION.md` on a clean commit containing the change passed a guarding test proven (via Rule 15 revert check or recorded failure) to fail when the change is reverted.
- **`closed-spec`**: Specification or documentation corrected under Rule 11, backed by vectors/streams or code inspection.
- **`owner-decision`**: Delegated owner decision recorded in `docs/VERIFICATION.md` under `Owner decisions (delegated)`, pending final implementation/verification where applicable.

> Note: All 12 rows previously marked `"Closed (verified)"` on `4d1a96f` without a recorded run in `docs/VERIFICATION.md` were downgraded on `fix/2.2.1` to `implemented` or `open` until backed by recorded clean-tree runs and Rule 15 revert checks.

## Summary Totals (2.6.0 Verified — 0 Open, 0 Implemented)

| Section / Appendix | Total Items | `verified` | `implemented` | `closed-spec` | `owner-decision` | `open` |
|---|---:|---:|---:|---:|---:|---:|
| Part A §1 (Memory Safety & Hangs) | 11 | 10 | 0 | 1 | 0 | 0 |
| Part A §2 (Decode Correctness & SIMD Parity) | 9 | 9 | 0 | 0 | 0 | 0 |
| Part A §3 (Build Warnings, Gating & CI) | 8 | 7 | 0 | 1 | 0 | 0 |
| Appendix 1 (Spec §§1–3: Container & Integer Frames) | 39 | 22 | 0 | 17 | 0 | 0 |
| Appendix 2 (Spec §§4–8 & Part B Ref Decoder) | 33 | 23 | 0 | 10 | 0 | 0 |
| Appendix 3 (Product Claims, CLI, I/O, Compat, Licensing & Release) | 50 | 40 | 0 | 10 | 0 | 0 |
| **Programme Subtotal** | **150** | **111** | **0** | **39** | **0** | **0** |
| Review Defects (`D1`–`D22`) | 22 | 22 | 0 | 0 | 0 | 0 |
| Spec/Code Mismatches (`S1`–`S12`) | 12 | 9 | 0 | 3 | 0 | 0 |
| Round-2 New Defects (`N1`–`N9`) | 9 | 8 | 0 | 1 | 0 | 0 |
| 2.3.0 Determinism & Release Audit (`V230-01`–`V230-04`) | 4 | 4 | 0 | 0 | 0 | 0 |
| 2.4.0 AArch64 NEON Decode & Parity (`V240-01`–`V240-04`) | 4 | 4 | 0 | 0 | 0 | 0 |
| 2.5.0 Improvement Programme (`V250-01`–`V250-05`) | 5 | 5 | 0 | 0 | 0 | 0 |
| 2.6.0 Improvement Programme (`V260-01`–`V260-06`) | 6 | 6 | 0 | 0 | 0 | 0 |

---

## 2.6.0 Improvement Programme (`V260-01`–`V260-06`)

| ID | Item | Status | Commit | Guard / Verification Record | Notes |
|---|---|---|---|---|---|
| V260-01 | Corpus v2 completion, 14-page licence audit (`2026-12-12`), widened `bench.yml` triggers, and `2.5` fuzz/v2 citations | `verified` | `fdce0a2, f272d34` | `bench_public.py --manifest tools/public_corpus_v2.json --validate-manifest`, PR #23 (`23/23`, `48952668100`–`48952668122`), `main` push (`23/23`, `48955990368`–`48955990454`) | All 14 new source pages explicitly state CC0-1.0 / Public Domain Mark 1.0 / PD-USGov-NASA (`0` tracks replaced) |
| V260-02 | `-p2` regression recovery via zero-MAC `FastRans16` cost-table planning (`include/takx/takx_rans_encode.hpp`) | `verified` | `407dab3, 8a6d37b, 1882408` | Exp 7.1 (`48957384587`), Exp 9.4 (`48969783988`), PR #24 (`23/23`, `48972192363`–`48972192444`), `main` (`23/23`, `48975401249`–`48975401314`): v1 `22,741,653` B (`-2,527` vs `2.5.1`, `-987` vs `2.4.0`), v2 `43,732,006` B (`-4,098` B), `1.0000x` counted MACs on both; dedicated `2.6.0` unit tests `encoder_v260_p2_rans_planning_recovery`, `encoder_v260_preset_carryover_and_nesting`, `encoder_v260_8bit_low_sr_frame_cap_and_roundtrip` (`tests/unit/test_encoder_v260.cpp`) | `trials == 1` preserved; `-p0`/`-p1` unchanged; wall-clock `-p2` ratio vs `2.5.1` is `0.96x` (`49004866483`); CI revert proof `ca34a2b` ([run `50219073975`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/50219073975/job/154881929964)) failed all 3 new tests (`PASS=50, FAIL=3, TOTAL=53`) under ASan+UBSan |
| V260-03 | `-p3` `3.033x` work reduction vs `2.4.0` with `<= +0.02%` size delta at `-p3`/`-p4m` on v1 & v2 | `verified` | `407dab3, 8a6d37b, 1882408` | Exp 8.12 (`48959944775`), Exp 9.4 (`48969783988`), PR #24 (`23/23`, `48972192363`–`48972192444`), `main` (`23/23`, `48975401249`–`48975401314`): v1 `-p3` `22,575,770` B (`-0.0032%`, `798.34B` MACs = `3.0332x`), `-p4m` `22,531,583` B (`-0.0041%`); v2 `-p3` `43,426,732` B (`-0.0495%`), `-p4m` `43,345,389` B (`-0.1756%`) | `32,768` `-p3` frames paired with `<= 16 kHz -> 8,192` and float `<= 24,576` caps plus NLMS/LPC pruning |
| V260-04 | Preset ladder (each preset no larger than the preset below: `p0 >= p1 >= p2 >= p3 >= p4 >= p4m`), `bench.yml` ordering gate, and 8-bit `11.025 kHz` fix | `verified` | `407dab3, c4897cf, 8a6d37b, 1882408` | Exp 9.4 (`48969783988`), PR #24 (`23/23`, `48972192363`–`48972192444`), `main` (`23/23`, `48975401249`–`48975401314`): `0/6` v1 & `0/20` v2 violations, `-p4m` MACs `0.9639x` v1 / `0.9557x` v2, Track 17 `73,209` B (`-1,401` vs Ref TAK); `--check-monotonic` fails `2.5.1` (`2` v1 / `11` v2 violations) & passes `2.6.0` (`0`/`0`) | Strictly encoder-side (`TKX2`/`TKXC` v2.1 unchanged); equal sizes allowed; enforced in `bench.yml`, `bench_public.py`, and `check_docs.py` |
| V260-05 | Public Corpus v1 interleaved median-of-5 encode/decode timing ratio CI job (`.github/workflows/timing.yml`, `tools/bench_timing.py`) | `verified` | `d60a014, 9ec7a32` | PR #25 (`22/22`: `48980422938` `Timing Ratio` `1/1` in `1h50m44s`, enc `1.01x`/`0.99x`/`0.98x`/`1.10x`/`0.96x`/`0.99x`, dec `1.01x`/`1.00x`/`1.00x`/`1.02x`/`1.00x`/`0.97x`, archived `docs/assets/experiments/timing_260_vs_251_48980422938.json`); `main` (`23/23`, `48991553180`–`48991553211`) | AB/BA interleaved per preset (`p0..p4m`), verifies deterministic bytes & bit-exact WAV SHA-256, reports ratios only |
| V260-06 | Release `v2.6.0` under release gate, asset digest audit, and tagged benchmark/timing tables | `verified` | `e926438, b887f07` | PR #26 (`23/23`, `48996233730`–`48996233890`), `main` release gate (`23/23`, `49000131809`–`49000131935`), tagged `Release` `49004866369` (`8/8`, `6/6` `SHA256SUMS.txt` match + SLSA), tagged `bench.yml` `49004866365` (`2/2`, `e3124b98...` + `07db3e07...`), tagged `timing.yml` `49004866483` (`1/1`, `timing_v260_vs_v251_49004866483.json`) | Format `TKX2`/`TKXC` v2.1 & decoders unchanged; release notes include both tagged corpus tables, tagged timing ratios, grown presets/tracks, and where TAK-X loses |

---

## 2.5.0 Improvement Programme (`V250-01`–`V250-05`)

| ID | Item | Status | Commit | Guard / Verification Record | Notes |
|---|---|---|---|---|---|
| V250-01 | Public reproducible CC0/PDM benchmark (`bench.yml`, `tools/public_corpus.json`, `tools/bench_public.py`) & `check_docs.py` drift gate | `verified` | `8d09cef, d8968d7, f1bddb9` | `bench.yml` (`48799664249` & `48799690000` byte-identical SHA-256 `9a49327d...`), `tools/check_docs.py` (`check_public_benchmark`), Build & Test `48787417184` (16/16), Build & Test `48819135085` (16/16) | All 6 source FLACs, 30 s excerpts, and 5 comparison tools SHA-256 pinned; OptimFROG & MPEG-4 ALS RM23 exclusions documented per license |
| V250-02 | Cheaper deterministic encoder search (work counter, 1/8-prefix NLMS racing, cost-table single-winner rANS, exact FFT autocorr, pruned PARCOR polish, per-frame cache) | `verified` | `5a6b9a8, 2bc0aa6, 2b618dd` | Standalone `5a6b9a8` (`48797213792`): `-p3` `3.179x` / `+0.0146%`, `-p4m` `3.674x` / `+0.0168%`; shipped `2.5.0` (`48835032351`): `-p3` `2.242x` fewer MACs (`-0.3178%`), `-p4m` `3.104x` fewer MACs (`-0.0946%`), `-p2` `+1,540` B (`+0.0068%`); `cpp_unit_tests` (`50/50`), `stream_hash_manifest` (`94/94`), Build & Test `48835022299` (16/16) | Archived in `docs/assets/experiments/bench_240_work_baseline_48778906455.json` & `bench_item5_v16_48797213792.json` vs `docs/assets/benchmark_public.json`; shipped build missed standalone `-p3` `>= 3.0x` work target (`2.242x`) and `-p4m` `>= 0.10%` shrink (`-0.0946%`), and regressed `-p2` (`+1,540` B) |
| V250-03 | Bidirectional long-to-short + short-to-long NLMS cascade selection (`src/takx/takx_nlms.cpp`) | `verified` | `8851ba3, 2bc0aa6, 2b618dd` | Standalone `8851ba3` (`48778914257`): `-p3` `-0.3320%`, `-p4m` `-0.1173%`; shipped `2.5.0` (`48835032351`): `-p3` `-0.3178%`, `-p4m` `-0.0946%` (below `0.10%` as shipped); `stream_hash_manifest` (`94/94`); Build & Test `48835022299` (16/16) | Archived in `docs/assets/experiments/bench_item6_long_short_48778914257.json`; stream format (`TKX2` v2.1) & decoders unchanged |
| V250-04 | Damaged-file recovery mode (`takc --recover`), `SeekTable` CRC-resync, exit code `2`, unit/integration tests, and fuzz target | `verified` | `bf652c7, 0637fe2` | `cpp_unit_tests`, `test_takx.py` (`99/99` incl. byte-flip recovery), live libFuzzer `fuzz.yml` runs `48882358202` (`1,834,874` runs, `0` crashes) & `48894522336` (`1,905,830` runs, `0` crashes, `llvm-cov` recovery hits `1.76k`/`14`/`65`/`4`); Build & Test `48779275430` (16/16), CodeQL `48779275473` (1/1) | Skips CRC-failed frames, writes silence for lost samples, reports lost ranges, exits `2` on partial recovery |
| V250-05 | Release-asset digest audit & tagged `bench.yml` parity (`v2.5.0`) | `verified` | `2b618dd` | `docs/VERIFICATION.md` (`v2.5.0` CI Verification Ledger), GitHub release asset digests vs `SHA256SUMS.txt` & SLSA attestations, `Public Corpus Benchmark` (`48835032351` & `48842162762`); Build & Test `48835022299` (16/16), Ref Compat `48835022293` (4/4), CodeQL `48835022301` (1/1), Release `48842162557` (8/8) | All 6 published `v2.5.0` archives verified matching `SHA256SUMS.txt` digests (`0` mismatches); `bench.yml` JSON SHA-256 `9a49327d...` verified byte-identical |

---

## 2.4.0 AArch64 NEON Decode & Parity (`V240-01`–`V240-04`)

| ID | Item | Status | Commit | Guard / Verification Record | Notes |
|---|---|---|---|---|---|
| V240-01 | TAK-X LPC synthesis (`i16`/`i32`), forward LPC (`i16`), and decorrelation FIR NEON kernels (`src/takx/takx_lpc.cpp`, `takx_subframe.cpp`, `takx_decorrelate.cpp`) | `verified` | `77818d3` | `simd_vs_scalar_differential_all_kernels` (`tests/unit/test_correctness_and_simd.cpp`), `conformance_vectors` (`611/611`), `takx_codec_suite` (`78/78`); Build & Test `48737845953` (16/16), Ref Compat `48737845952` (4/4), CodeQL `48737846019` (1/1) | Dispatched via `takx_subframe.cpp` and `takx_decorrelate.cpp` on AArch64; bit-identical to scalar reference |
| V240-02 | TAK-X legacy 64-tap NLMS decode and Cascaded Huber-NLMS NEON kernels (`src/takx/takx_nlms.cpp`) | `verified` | `77818d3` | `simd_vs_scalar_differential_all_kernels` (`tests/unit/test_correctness_and_simd.cpp`), `conformance_vectors` (`611/611`), `takx_codec_suite` (`78/78`); Build & Test `48737845953` (16/16), Ref Compat `48737845952` (4/4), CodeQL `48737846019` (1/1) | Covers legacy 64-tap NLMS decode (`run_nlms_decode_neon`) and `B in {1, 4, 8}` temporal (`16..512`) & cross-channel (`32/64`) Huber-NLMS |
| V240-03 | AArch64 NEON little-endian PCM packing (`src/takx/takx_codec.cpp`, `include/tak_decoder/simd_dot.hpp`) | `verified` | `77818d3` | `simd_vs_scalar_differential_all_kernels`, `conformance_vectors` (`611/611`), `roundtrip_suite` (`810/810`); Build & Test `48737845953` (16/16), Ref Compat `48737845952` (4/4), CodeQL `48737846019` (1/1) | TAK-X `Int16` mono/stereo, `Int24` stereo, `Int32` stereo + TAK 2.3.3 `pack_mono_i16_neon` & `pack_stereo_i16_neon` |
| V240-04 | ARM64 NEON-vs-scalar parity CI checks (`ubuntu-24.04-arm`, `macos-15`), unchanged `stream_hashes.json`, and hosted-runner ARM64 decode benchmark | `verified` | `77818d3, dcdb0a9` | `TAKX_DISABLE_SIMD=1` `test_conformance.py` (`611/611`) & `test_takx.py` (`78/78`) on `ubuntu-24.04-arm` + `macos-15`, `stream_hash_manifest` (`94/94`), `tools/bench_arm64_decode.py` on tagged `v2.4.0` `dcdb0a9` (`2.37x` s16 / `2.14x` s24; Build & Test `48745916637` 16/16); also measured `3.02x` / `2.64x` on PR #8 `48737845953` and `2.40x` / `2.17x` on `v2.5.0` tag `48835022299` | Output & `stream_hashes.json` unchanged (`0` diffs across all 7 CI targets) |

---

## 2.3.0 Cross-Platform Determinism & Release Audit (`V230-01`–`V230-04`)

| ID | Item | Status | Commit | Guard / Verification Record | Notes |
|---|---|---|---|---|---|
| V230-01 | Deterministic replacements for transcendental maths (`include/takx/det_math.hpp`) | `verified` | `92b11c9, 4e48b8d, b324b05` | `det_math_accuracy_and_simd_double_bit_identity` (`tests/unit/test_correctness_and_simd.cpp`), `stream_hash_manifest` (94/94 on all 7 targets); Build & Test `48497431567` (16/16), Release `48501684403` (8/8) | Replaced all `libm` transcendentals and `std::complex` on the TAK-X encoder path with deterministic IEEE-754 + integer `takx::det::*`, removed SIMD double FMA contractions (`0`-ULP vs scalar), and replaced unstable sorts with `std::stable_sort` |
| V230-02 | Override-free stream-hash manifest and override-rejection test | `verified` | `92b11c9, b324b05` | `tests/test_stream_hashes.py` (`stream_hash_manifest`, 39 hashes / 94 checks, fails if `platform_overrides` appears), `tools/check_docs.py` (`check_stream_hashes_no_overrides`); Build & Test `48497431567` (16/16), Release `48501684403` (8/8) | Schema v3 `tests/conformance/stream_hashes.json` pins 39 universal SHA-256 hashes (incl. `-pMax` and hybrid `-lossy3`, SIMD == scalar and thread determinism) with zero `platform_overrides` across all 7 CI targets |
| V230-03 | CI check rejecting new transcendental calls in TAK-X encoder sources | `verified` | `92b11c9, b324b05` | `tools/check_docs.py` (`check_takx_no_libm_transcendentals`, `check_takx_no_unstable_sort`) in `Code Quality` job; Build & Test `48497431567` (16/16), Release `48501684403` (8/8) | Automated CI check scans `include/takx/` and `src/takx/` and fails if any `libm` transcendental or unstable `std::sort`/`partial_sort`/`nth_element` call is introduced |
| V230-04 | Release-asset digest audit (`v2.3.0`) | `verified` | `b324b05, db1a052` | `docs/VERIFICATION.md` (`v2.3.0` CI Verification Ledger), GitHub release asset digests vs `SHA256SUMS.txt` & SLSA build-provenance attestations; Build & Test `48497431567` (16/16), Release `48501684403` (8/8) | All 6 published `v2.3.0` archives (`linux-x64`, `linux-arm64`, `linux-x86`, `macos-arm64`, `windows-x64`, `windows-x86`) verified matching `SHA256SUMS.txt` digests and SLSA attestations |

---

## Round 1 & Round 2 Review Tracking (`D1`–`D22`, `S1`–`S12`, `N1`–`N9`)

### Defects `D1`–`D22`

| ID | Defect | Status | Commit | Guard / Verification Record | Notes |
|---|---|---|---|---|---|
| D1 | 33 CRLF text files & `.gitattributes` + `i/crlf` check | `verified` | `6c854c8, 4d1a96f, 0cb571d` | tools/check_docs.py (check_line_endings), takdecomp_matrix.sh; Runs 7b & 10 (0 i/crlf) | All tracked text files LF; .gitattributes enforces LF; check_line_endings fails if git fails |
| D2 | Restored `v2.1.1` vectors + secondary hardening (`N4`, `N5`) | `verified` | `4d1a96f, a84556f` | test_conformance.py (611/611 incl. v2.1.1 .takxc & seek), reference_decoder.py (162/162); Runs 7a, 8, 9 | v2_1_1/ byte-identical to 31a6b3b, write-protected; 6 diverging vectors renamed to v22_*; fail-if-missing |
| D3 | Legacy 64-tap NLMS exact 64-bit `E` & compatibility note | `verified` | `0a9b6c8, b1c2ff6, cbfad84` | simd_vs_scalar_differential_all_kernels, docs/TAKX_FORMAT.md §3.5, CHANGELOG.md; Runs 7a, 8, 9 | Delegated Option (a): exact 64-bit E normative; 2.0.0 AVX2 legacy-stream break documented explicitly |
| D4 | `expand_parcor_levinson` raise bound `2^44` -> `2^48` + KAT | `verified` | `cbfad84` | known_answer_predictor_arithmetic_from_spec (q30/q31), Runs 5, 6 (revert-confirmed), 7a, 8, 9 | Delegated Option (b): kLevinsonSafetyLimit raised to 2^48 in C++, spec, reference_decoder.py, and manifest |
| D5 | Hybrid TAK 2.3.3 `FrameEncoder` frame size mismatch | `verified` | `4d1a96f` | test_tak_compat_extended.py (8-bit 96 kHz -p4 -lossy2 -c), Runs 2, 6 (revert-confirmed), 7a | Unconditional corr_cfg.frame_size_limit = frame_samples |
| D6 | `31a6b3b` vs HEAD byte comparison + FP contraction + manifest | `verified` | `6e7279f` | Run 4 (31a6b3b vs fix/2.2.1: 88/88 TAK-X + 30/30 TAK 2.3.3 identical), Runs 5, 7a, 8 (82/82 Clang x64, MSVC x64 & x86) | -ffp-contract=off, /fp:precise, -msse2 -mfpmath=sse; manifest covers all presets incl. -pMax |
| D7 | Conformance error needles (`R8.28`, `R8.93`, float/R8 gaps) | `verified` | `a84556f` | generate_vectors.py (RULE_EXPECTED_KEYWORDS), test_conformance.py (611/611, 111 invalid), reference_decoder.py (162/162); Runs 7a, 8, 9 | Dropped / truncation heuristic; CLI --seek reaches decode_stream (R8.27/R8.28); added 15 App2-E1/E2 invalid vectors |
| D8 | Fuzz infrastructure (`fuzzer-no-link`, corpus, `N3` pairs, mutator) | `verified` | `4d1a96f, 7f79453, f24628d` | fuzz_corpus_replay_{takx,takxc,tak,io} (456 inputs, 29 seeds), sanitizer_fuzz_suite (35/35, 336 streams), Run 11 (N3 llvm-cov), Run 15 (CI fuzz.yml 4/4, 804,509 runs, 0 crashes) | Committed corpus, N3 replay coverage, ASan+UBSan, Linux libFuzzer -fsanitize=fuzzer-no-link & CRC-repairing mutators all verified in CI (48176542728) |
| D9 | 32-bit length wrap tests (`0xFFFFFFFF`, `0x40000001`) on Win32 | `verified` | `4d1a96f, c2dda42` | length_wrap_32bit_rejected, Runs 5, 6 (Win32 revert-confirmed), 8 (MSVC Win32 43/43) | Verified on real 32-bit Win32 size_t with res_len=0xFFFFFFFF & TKST cnt=0x40000001 |
| D10 | Atomic temp output on all paths (incl. `.tak` decode) | `verified` | `4d1a96f, d9fd543, 687b8c4` | file_cleanup_guards_no_use_after_scope_on_failure, test_tak_compat_extended.py (N2 -ihs + <out>.tmp); Runs 6 (revert-confirmed), 7a, 8, 9 | All output paths use unique sibling temp files + atomic replace; hybrid main/sidecar sequential rename documented |
| D11 | MS-ADPCM signed overflow & FFmpeg upper clamp (`N6`) | `verified` | `4d1a96f, d9fd543` | io_containers_memory_safety_and_hangs (bit-exact vs FFmpeg 9.0.2), Runs 5, 6 (UBSan revert-confirmed), 7a, 8, 9 | int64_t MS-ADPCM prediction/adaptation with FFmpeg INT_MAX/768 (2,796,202) delta clamp |
| D12 | Non-PR workflow concurrency (`github.run_id`) | `verified` | `df9320f` | .github/workflows/{ci,matrix_compat,codeql,fuzz}.yml; Run 15 (CI runs 48176528519, 48176532734, 48176538044, 48176542728) | Non-PR runs grouped by github.run_id verified live across all 4 workflows in CI |
| D13 | QOA trailing bytes (1–7 bytes accepted) | `verified` | `4d1a96f` | io_containers_memory_safety_and_hangs, Runs 1, 3, 5, 6 (revert-confirmed), 7a, 8, 9 | QOA stops cleanly when < 8 bytes remain or total_samples reached |
| D14 | `HasSeekTable` on unseekable/stdout & header patch check | `verified` | `fa4cf39` | src/takx/takx_encode.cpp, test_takx.py (78/78 incl. pipes), docs/TAKX_FORMAT.md §2.3; Run 7a | Header-patch write failures propagate; spec clarifies SeekTableOffset == 0 authoritative on unseekable/stdout streams |
| D15 | Sidecar MD5 check under `--seek` when `HasMd5` clear | `verified` | `4d1a96f, 8af10a0` | guards_for_d15_s1_s5_s8_s12_and_app2_a2, Runs 5, 6 (revert-confirmed), 7a, 8, 9 | Verifies sidecar LossyMD5 under --seek whenever HasMd5 set or main footer digest non-zero |
| D16 | Sanitizer mutation counts restored (40/25/25) | `verified` | `4d1a96f, 7f79453` | sanitizer_fuzz_suite (35/35, 336 fuzz streams, san_hits=0); Run 9 | Restored 40/25/25 mutation counts plus .takc & multi-chunk structured length mutants |
| D17 | Fixture edge cases (`odd.tak`, `head.tak`, `tail2.tak`) | `verified` | `df9320f` | regenerate_ref_fixtures.py --verify-only (11/11), test_tak_compat_extended.py (D17 check); Runs 7a & 7b | Restored odd 1-byte WAV footer (odd.tak) and 20-sample partial final frames (head.tak, tail2.tak) from MIT WAVs via pinned Takc.exe |
| D18 | `takdecomp_matrix.sh` `$REF` + E6 explicit `[SKIP]` | `verified` | `4d1a96f, 8af10a0` | takdecomp_matrix.sh (69/69), test_tak_compat_extended.py (97/97); Runs 7a & 7b | $REF variable fixed; E6 emits explicit [SKIP] when Takc.exe absent and cross-checks all 17 presets when present |
| D19 | Windows UTF-8 across toolchains & console CP restore | `verified` | `df9320f` | test_tak_compat_extended.py (café_αβγ_テスト on Clang 23 & MSVC), binary activeCodePage manifest check; Runs 7a & 8 | Wide-argv GetCommandLineW + ConsoleCpGuard CP restore + UTF-8 manifest on MSVC & Clang-MSVC (MinGW .rc configured, untested locally) |
| D20 | `release.yml` tag-push-only & latest workflow run check | `verified` | `4d1a96f` | .github/workflows/release.yml; Release run 48201715919 (v2.2.2, 8/8 PASS) | Pre-flight checks latest workflow runs on SHA; publishes only on tag push (verified end-to-end on v2.2.2 tag push 74cd7aa) |
| D21 | `-md5` help, dead `check_md5` param, `.tak` vs `.takx` rule | `verified` | `4d1a96f, b1c2ff6, df9320f` | takc.cpp (--help), takc_takx.cpp, test_tak_compat_extended.py (97/97), takdecomp_matrix.sh (69/69); Runs 7a & 7b | Delegated Option (a): .tak -t matches Takc.exe; .takx always verifies MD5; dead check_md5 parameter removed |
| D22 | `.clang-tidy` enable widening checks & clean all TUs | `verified` | `7311ced, 0cb571d` | .clang-tidy, clang-tidy --warnings-as-errors='*' (49/49 TUs clean); Run 10 | Re-enabled both bugprone widening checks and resolved all 239 findings |

### Specification vs Code Mismatches `S1`–`S12`

| ID | Mismatch | Status | Commit | Guard / Verification Record | Notes |
|---|---|---|---|---|---|
| S1 | Main `WaveMeta` after first `AudioFrame` ignored deterministically | `verified` | `4d1a96f, 8af10a0` | guards_for_d15_s1_s5_s8_s12_and_app2_a2 (-tn1 & -tn4); Runs 5, 6 (revert-confirmed), 7a, 8, 9 | Main-stream WaveMeta after first AudioFrame ignored deterministically |
| S2 | `.takxc` `WaveMeta` precedence with fallback to `.takx` `WaveMeta` | `verified` | `b1c2ff6, fa4cf39` | spec_parity_s2_s3_s4_s7_s11, reference_decoder.py (162/162); Runs 7a, 8, 9 | Delegated Option (a): .takxc WaveMeta wins when present, else falls back to .takx WaveMeta |
| S3 | `.takxc` `WaveMeta` with `head_len == 0` | `verified` | `fa4cf39` | spec_parity_s2_s3_s4_s7_s11, reference_decoder.py (162/162); Runs 7a, 8, 9 | Tracks has_corr_wave_meta boolean so head_len == 0 matches .takx behavior |
| S4 | RIFF/RF64 choice vs advisory `TotalSamples` + spec header bytes | `verified` | `fa4cf39` | spec_parity_s2_s3_s4_s7_s11, docs/TAKX_FORMAT.md §2.3; Runs 7a, 8, 9 | Preserves initial RIFF/RF64 header size on patch; synthesized header documented byte-for-byte |
| S5 | Corrupt CRC-valid `SeekTable` fallback on `--seek` | `verified` | `4d1a96f, 8af10a0` | guards_for_d15_s1_s5_s8_s12_and_app2_a2; Runs 5, 6 (revert-confirmed), 7a, 8, 9 | CRC-valid malformed SeekTable falls back cleanly to linear scan on --seek |
| S6 | Spec contradiction (`:75` vs `:209` metadata validation on seek) | `closed-spec` | `fa4cf39` | docs/TAKX_FORMAT.md §§2, 2.5 | Reconciled sequential metadata validation vs --seek CRC/type skipping and SeekTable fallback |
| S7 | Validate later `.takxc` `WaveMeta`/`TagMeta`/`SeekTable` payloads | `verified` | `fa4cf39` | spec_parity_s2_s3_s4_s7_s11, reference_decoder.py (162/162); Runs 7a, 8, 9 | Later .takxc WaveMeta/TagMeta/SeekTable payloads validated in both C++ and Python reference decoder |
| S8 | Verify `CorrFrame` CRC before `< 12` size check under `--seek` | `verified` | `4d1a96f, 8af10a0` | guards_for_d15_s1_s5_s8_s12_and_app2_a2; Runs 5, 6 (revert-confirmed), 7a, 8, 9 | CorrFrame CRC-32 verified before payload length < 12 check under --seek |
| S9 | Spec `gi == 0` clamp wording (`docs/TAKX_FORMAT.md`) | `closed-spec` | `fa4cf39` | docs/TAKX_FORMAT.md §3.5 | Clarified gi == 0 skips prediction and RangeClamp, matching C++ & Python reference decoder |
| S10 | `HasSeekTable` on stdout / failed header patch | `closed-spec` | `fa4cf39` | docs/TAKX_FORMAT.md §2.3, src/takx/takx_encode.cpp; Run 7a | Tied to D14: documents SeekTableOffset == 0 on unseekable/stdout streams |
| S11 | Spec memory bound + cap `TagMeta` accumulation | `verified` | `fa4cf39` | spec_parity_s2_s3_s4_s7_s11, docs/TAKX_FORMAT.md §7; Runs 7a, 8, 9 | Enforced cumulative 65,536-key / 64 MiB TagMeta cap and documented real decoder memory bounds |
| S12 | Lossy int sample range check on `--seek` hybrid path | `verified` | `4d1a96f, 8af10a0` | guards_for_d15_s1_s5_s8_s12_and_app2_a2; Runs 5, 6 (revert-confirmed), 7a, 8, 9 | Lossy int sample range check enforced on hybrid --seek path |

### Round-2 New Defects `N1`–`N9`

| ID | Defect | Status | Commit | Guard / Verification Record | Notes |
|---|---|---|---|---|---|
| N1 | Stack use-after-scope UB in 3 file cleanup guards | `verified` | `3e6c372` | file_cleanup_guards_no_use_after_scope_on_failure; Run 14 (WSL2 Linux GCC 15.2 ASan revert-confirmed: stack-use-after-scope RC=134 on revert vs 43/43 PASS fixed), Run 15 (Linux Clang ASan CI 48176528519 PASS) | Fixed stack use-after-scope UB in all 3 file cleanup guards; verified & revert-confirmed on real Linux Itanium-ABI ASan |
| N2 | Hollow D10 CLI test (`test_tak_compat_extended.py:470-481`) | `verified` | `687b8c4` | test_tak_compat_extended.py (-ihs incomplete sample), file_cleanup_guards_no_use_after_scope_on_failure; Runs 6 (revert-confirmed), 7a | Confirmed failing on revert (sentinel clobbered) and passing with D10 |
| N3 | Hollow `fuzz_corpus_replay_takxc` (no concatenated pairs) | `verified` | `7f79453` | tests/fuzz/corpus/takxc/ (5 concatenated pairs), isolated takx_fuzz_replay_takxc llvm-cov profile; Run 11 | Run 11 llvm-cov confirms read_seq_corr_frame executed 4x + apply_correction_{int,float32,float64} executed under replay |
| N4 | Silent skip when `v2_1_1/` missing; sidecar & seek unchecked | `verified` | `a84556f` | test_conformance.py (611/611), reference_decoder.py (162/162); Runs 7a, 8, 9 | Fails if v2_1_1/manifest.json missing; verifies v2.1.1 .takxc (-c/-noc) and seek_range |
| N5 | `generate_vectors.py` lacks overwrite guard & reuses `v2.1.1` names | `verified` | `a84556f` | tests/conformance/generate_vectors.py, test_conformance.py (611/611); Runs 7a, 8, 9 | Refuses writes into v2_1_1/ and snapshots hashes before/after; renamed 6 diverging vectors to v22_* |
| N6 | MS-ADPCM `delta` upper clamp vs FFmpeg undocumented | `verified` | `d9fd543` | src/io/pcm_containers.cpp, io_containers_memory_safety_and_hangs; Runs 5, 6, 7a, 8, 9 | Matched FFmpeg INT_MAX/768 delta clamp and verified bit-exact sample output against FFmpeg 9.0.2 |
| N7 | `v2.2.0` tagged without recorded run | `verified` | `b1c2ff6, 3b620d6` | docs/VERIFICATION.md (Runs 7a-12 on clean 3b620d6) | Delegated decision #1: v2.2.0 left untouched/unpublished; v2.2.1 verified cleanly before tag & release |
| N8 | Process discipline (small commits, Rule 15 revert checks, CHANGELOG) | `verified` | `97e0681..3b620d6` | 18 focused commits on fix/2.2.1, Run 6 (11/11 Rule 15 revert checks), CHANGELOG.md, docs/VERIFICATION.md | Full process discipline restored; every change committed cleanly, revert-checked, and logged |
| N9 | README Build & Test badge reflects last CI run (`31a6b3b`) | `closed-spec` | `3b620d6` | README.md CI-paused status notice, tools/check_docs.py; Run 10 | README states explicitly at top that GitHub Actions is paused and badges reflect v2.1.1 (31a6b3b) |


---

## Part A — Code Review, Process, Licensing & Documentation

### §1. Memory Safety & Hangs on Untrusted Input

| ID | Requirement / Defect | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| A1-01 | `WaveMeta` 64-bit wrap heap over-read (`takx_codec.cpp:2127`, `:1958`) | `verified` | `53d708d, a84556f` | wavemeta_64bit_wrap_rejected_main_and_sidecar, r8_10/r8_86 invalid vectors; Runs 7a, 8, 9 (ASan+UBSan) | Overflow-free ByteReader subtraction check on main and sidecar WaveMeta |
| A1-02 | IMA-ADPCM stack overflow (`pcm_containers.cpp:374`, `ch > 32`) | `verified` | `53d708d, 7f79453` | io_containers_memory_safety_and_hangs, fuzz/corpus/io/seed_ima_adpcm_ch33.wav; Runs 7a, 8, 9 | Reject ch == 0 \|\| ch > 32 at fmt parse |
| A1-03 | RF64 `ds64` heap over-read (`pcm_containers.cpp:307-308`) | `verified` | `53d708d, 7f79453` | io_containers_memory_safety_and_hangs, fuzz/corpus/io/seed_rf64_ds64_overread.rf64; Runs 7a, 8, 9 | Reject ds64_data_sz > remaining |
| A1-04 | AIFF `SSND` 32-bit offset wrap (`pcm_containers.cpp:640`) | `verified` | `53d708d, 7f79453` | io_containers_memory_safety_and_hangs, fuzz/corpus/io/seed_aiff_ssnd_wrap.aiff; Runs 7a, 8, 9 | Checked offset <= body.size() - 8u via ByteReader |
| A1-05 | Unvalidated WAV/Wave64/CAF `block_align`/`bps` & G.711 div-by-zero | `verified` | `53d708d, 7f79453` | io_containers_memory_safety_and_hangs, fuzz/corpus/io/seed_g711_ch0.wav; Runs 7a, 8, 9 | Validated channels, bps, block_align, and format tags across WAV/Wave64/CAF |
| A1-06 | Infinite loops: Wave64 `pos + adv` wrap & sidecar `--seek` skip | `verified` | `53d708d, 7f79453` | sidecar_seek_skip_oversized_length_no_hang, io_containers_memory_safety_and_hangs, seed_w64_loop.w64; Runs 7a, 8, 9 (60s timeout) | Subtraction advance on Wave64; capped & CRC-verified sidecar skip |
| A1-07 | 32-bit length wraps (`takx_predictor`, `takx_float`, `takx_codec`, `seek_index`) | `verified` | `53d708d, 4d1a96f, c2dda42` | length_wrap_32bit_rejected; Runs 5, 6 (Win32 revert-confirmed), 8 (MSVC Win32 43/43), 9 | ByteReader subtraction checks + seek_index division check verified on 32-bit Win32 |
| A1-08 | Unbounded allocations (`native_flac.cpp`, `native_qoa.cpp`, ADPCM, TAK-X chunk reads) | `verified` | `53d708d, d9fd543, 7f79453` | io_containers_memory_safety_and_hangs (FLAC, QOA, IMA-ADPCM, truncated 256 MiB TAK-X); Runs 7a, 8, 9 | Slab-bounded 64 KiB read_chunk_payload across TAK-X chunks + FLAC/QOA/ADPCM caps |
| A1-09 | Signed overflow (`std::abs(INT64_MIN)`, Levinson, scalar LPC, FLAC FIXED/LPC, QOA enc, MS-ADPCM) | `verified` | `53d708d, 4d1a96f, cbfad84, d9fd543` | int64_min_residual_rejected_int_and_float32, levinson_and_dense_lpc_signed_overflow_safe, io_containers_memory_safety_and_hangs; Runs 6 (UBSan revert), 7a, 8, 9 | exceeds_safety_limit() + Int128 + \|a[j]\| <= 2^48 (D4) + FFmpeg-aligned MS-ADPCM (D11/N6) |
| A1-10 | Unified bounds-checked reader (`include/takx/byte_reader.hpp`) | `verified` | `53d708d, 3b620d6` | byte_reader_and_int128_arithmetic, SECURITY.md; Runs 7a, 8, 9 | Unified takx::ByteReader used across container/frame/metadata/I/O bounds checks; SECURITY.md states exact scope accurately |
| A1-11 | `SECURITY.md` absolutes replaced with enforced checks & tested coverage | `closed-spec` | `53d708d, 3b620d6` | SECURITY.md, tools/check_docs.py; Run 10 | Replaced absolutes with exact scope of enforced bounds, ByteReader coverage, 29 fuzz seeds, and tested platforms |

### §2. Decode Correctness & SIMD Parity

| ID | Requirement / Defect | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| A2-01 | Legacy 64-tap NLMS AVX2 vs scalar energy `E` parity (`3-R99`) | `verified` | `0a9b6c8, b1c2ff6, cbfad84` | simd_vs_scalar_differential_all_kernels, docs/TAKX_FORMAT.md §3.5; Runs 7a, 8, 9 | Delegated D3 Option (a): exact 64-bit E normative across AVX2 & scalar; 2.0.0 AVX2 break documented |
| A2-02 | Golomb-Rice quotient `q == 4096` accepted (`4.1-R4`, `App2-B3`) | `verified` | `0a9b6c8` | golomb_rice_q_4096_boundary; Runs 7a, 8, 9 | read_unary_zeros accepts q <= 4096 and rejects q >= 4097 |
| A2-03 | Encoder chunk/SeekTable/WaveMeta/TagMeta caps (`App1-A3`, `App1-A4`) | `verified` | `0a9b6c8, 8af10a0, fa4cf39` | encoder_and_metadata_caps_enforced (11,184,809-entry SeekTable & oversize writer caps); Runs 7a, 8, 9 | Caps enforced before writing; SeekTable omitted & HasSeekTable cleared above 11,184,808 frames |
| A2-04 | `ExactFile` flag accuracy (`App1-B4`) | `verified` | `0a9b6c8` | exact_file_flag_and_tkx1_rejection; Runs 7a, 8, 9 | ExactFile set only when tail captured or absent and metadata <= 256 MiB |
| A2-05 | Range decode (`--seek`) integrity, continuity, fallback stream clear (`App1-A1/A2`, `App2-A3`) | `verified` | `0a9b6c8, 4d1a96f, 8af10a0` | range_decode_integrity_and_fallback_and_write_errors, guards_for_d15_s1_s5_s8_s12_and_app2_a2; Runs 6, 7a, 8, 9 | CRC/type checks, continuity, exact sample count, stream clear on fallback |
| A2-06 | Write errors preserved on `decode_stream` exit (`takx_codec.cpp:2311`) | `verified` | `0a9b6c8` | range_decode_integrity_and_fallback_and_write_errors; Runs 7a, 8, 9 | Preserves write errors and checks flush on sequential & seek paths |
| A2-07 | Unified MD5 verification rules (`App2-A1/A2/B8`, `App3-B8`) | `verified` | `0a9b6c8, 4d1a96f, 8af10a0, df9320f` | md5_rules_and_crc_before_header_checks, guards_for_d15_s1_s5_s8_s12_and_app2_a2, takdecomp_matrix.sh; Runs 6, 7a, 7b, 8, 9 | Delegated D21 Option (a): .takx always verifies stored MD5 & sidecar; .tak -t matches Takc.exe |
| A2-08 | Remove unimplemented `"TKX1"` acceptance (`App1-D1`, `App2-D3`) | `verified` | `0a9b6c8` | exact_file_flag_and_tkx1_rejection; Runs 7a, 8, 9 | TKX2 only across codec & transcoder |
| A2-09 | Per-kernel SIMD vs scalar differential unit tests + `TAKX_DISABLE_SIMD` | `verified` | `0a9b6c8, 8af10a0` | simd_vs_scalar_differential_all_kernels, conformance_vectors under AVX2 & TAKX_DISABLE_SIMD=1 (611/611); Runs 7a, 8, 9 | Edge FIR, dense LPC, Huber, legacy NLMS, TAK reconstruct_subframe differential tests |

### §3. Build Warnings, Gating & CI Hardening

| ID | Requirement / Defect | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| A3-01 | Fix GCC `-Warray-bounds` (`seek_index.hpp`) + `TAKX_WERROR` option | `verified` | `53d708d, 4b13ec7, c2dda42, 5aa5ab1` | Run 15 (CI 48176528519: 0 warnings under -Werror / /WX across Linux x64 GCC/Clang, Linux ARM64 GCC, Linux x86 -m32 GCC, macOS ARM64 AppleClang, Windows x64/x86 MSVC) | seek_index.hpp fixed & TAKX_WERROR=ON verified across all 7 CI targets |
| A3-02 | Top-level `permissions: contents: read`, `concurrency`, `timeout-minutes` | `verified` | `4b13ec7, df9320f, f24628d` | Run 15 (CI runs 48176528519, 48176532734, 48176538044, 48176542728) | Least-privilege permissions, github.run_id non-PR concurrency, and timeouts verified live across all workflows |
| A3-03 | `release.yml` pre-flight check, least-privilege publish, attestations, `workflow_dispatch` | `verified` | `4b13ec7, 4d1a96f` | .github/workflows/release.yml; Release run 48201715919 (v2.2.2, 8/8 PASS: 6 archives, SHA256SUMS.txt, SLSA attestations) | Pre-flight checks latest workflow runs on SHA; least-privilege publish; SLSA attestations; tag-push-only (verified end-to-end on v2.2.2 tag push 74cd7aa) |
| A3-04 | Pin Chocolatey `ffmpeg` version (`ci.yml`) & `subprocess` timeout (`test_sanitizers.py`) | `verified` | `4b13ec7` | Run 15 (CI 48176528519: Windows Chocolatey ffmpeg 9.0.2 & Linux ASan test_sanitizers timeout_sec=15 PASS) | Both pinned Chocolatey ffmpeg 9.0.2 and sanitizer subprocess timeout verified live in CI |
| A3-05 | Shard `test_encoder_matrix.py` across 3 jobs in `matrix_compat.yml` | `verified` | `4b13ec7` | Run 15 (CI 48176532734: 3/3 Encoder Matrix shards 810/810 PASS under Linux + Wine) | 3-shard encoder matrix verified live in CI |
| A3-06 | Expand `.clang-tidy` (`src/io` + narrowing/widening checks) | `verified` | `4b13ec7, 7311ced, 0cb571d` | clang-tidy --warnings-as-errors='*' (49/49 TUs clean with both widening checks enabled); Run 10 | Same as D22 |
| A3-07 | Windows/macOS `find_package` + `FetchContent` + `TAKX_REQUIRE_PYTHON` + README build cmds | `verified` | `4b13ec7` | Runs 7a (single-cmd clang++ & TAKX_REQUIRE_PYTHON=ON) & 12 (find_package full + takx_mit & FetchContent); ci.yml configured | All consumer & README build flows verified locally on Windows (Linux/macOS CI jobs paused) |
| A3-08 | Branch protection & repo settings `gh api` commands committed | `closed-spec` | `0cb571d` | docs/REPOSITORY_SETTINGS.md | Exact gh api branch-protection commands committed; main kept unprotected while GitHub Actions is paused |

---

## Appendix 1 — TAK-X Format Specification §§1–3

| ID | Requirement Area | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| App1-A1 | Range decode integrity checks (`codec:1860-1929`) | `verified` | `0a9b6c8, 4d1a96f, 8af10a0` | range_decode_integrity_and_fallback_and_write_errors, guards_for_d15_s1_s5_s8_s12_and_app2_a2; Runs 6, 7a, 8, 9 | CRC/type/continuity/exact sample count checks verified on --seek |
| App1-A2 | Seek fallback `clear()` & subtraction offset check (`codec:1579,1731,1759`) | `verified` | `0a9b6c8` | range_decode_integrity_and_fallback_and_write_errors; Runs 7a, 8, 9 | takx_in.clear() & corr_in->clear() before linear fallback; subtraction offset checks |
| App1-A3 | Encoder payload/metadata/tag caps (`codec:386,419,467`) | `verified` | `0a9b6c8, 8af10a0` | encoder_and_metadata_caps_enforced (oversize chunk/SeekTable/WaveMeta/TagMeta writers); Runs 7a, 8, 9 | Validated before any byte is written |
| App1-A4 | Policy for streams > 11,184,808 frames | `verified` | `0a9b6c8, b1c2ff6, 8af10a0` | encoder_and_metadata_caps_enforced (11,184,809 entries); Runs 7a, 8, 9 | Delegated decision #7: omit SeekTable & clear HasSeekTable above 11,184,808 frames |
| App1-B1 | `WaveMeta` subtraction check (`codec:2127,1958`) | `verified` | `53d708d, a84556f` | wavemeta_64bit_wrap_rejected_main_and_sidecar, r8_10/r8_86; Runs 7a, 8, 9 | Same as A1-01 |
| App1-B2 | Legacy NLMS AVX2/scalar `E` parity (`takx_nlms.cpp:350-355`) | `verified` | `0a9b6c8, b1c2ff6, cbfad84` | simd_vs_scalar_differential_all_kernels, legacy NLMS vector; Runs 7a, 8, 9 | Same as D3 / A2-01 |
| App1-B3 | `takx_predictor.cpp:803` subtraction length checks | `verified` | `53d708d, 4d1a96f, c2dda42` | length_wrap_32bit_rejected; Runs 5, 6 (Win32 revert), 8 (MSVC Win32), 9 | All decode_int_frame reads via ByteReader |
| App1-B4 | `ExactFile` flag only when tail captured (`codec:1155-1156`) | `verified` | `0a9b6c8` | exact_file_flag_and_tkx1_rejection; Runs 7a, 8, 9 | ExactFile clear when tail uncaptured; --strict-archival fails |
| App1-B5 | Write zero MD5 in footer when `write_md5 == false` (`codec:1448`) | `verified` | `0a9b6c8` | md5_rules_and_crc_before_header_checks; Runs 7a, 8, 9 | Footer bytes 25..40 zero when write_md5 == false |
| App1-B6 | Per-type chunk caps in `inspect_stream` & range decode (`codec:1556,1869`) | `verified` | `0a9b6c8` | range_decode_integrity_and_fallback_and_write_errors; Runs 7a, 8, 9 | 256 MiB cap for WaveMeta, 64 MiB for all other chunk types |
| App1-B7 | `expand_parcor_levinson` signed overflow (`takx_lpc.cpp:282-296`) | `verified` | `53d708d, cbfad84` | levinson_and_dense_lpc_signed_overflow_safe, known_answer_predictor_arithmetic_from_spec; Runs 5, 6 (revert), 7a, 8, 9 | Delegated D4 Option (b): Int128 + \|a[j]\| <= 2^48 |
| App1-B8 | Scalar dense LPC signed overflow (`takx_subframe.cpp:675`, `takx_lpc.cpp:547,846`) | `verified` | `53d708d` | levinson_and_dense_lpc_signed_overflow_safe; Runs 7a, 8, 9 (UBSan clean) | Exact Int128 scalar LPC accumulation |
| App1-D1 | Remove `"TKX1"` from `is_takx_magic` / transcoder / header | `verified` | `0a9b6c8` | exact_file_flag_and_tkx1_rejection; Runs 7a, 8, 9 | TKX2 only across codec & transcoder |
| App1-D2 | Legacy `run_nlms` encode direction retained solely as test helper | `verified` | `0a9b6c8, df9320f` | run_nlms_decode in takx_core, test-only encoder helper in test_predictors.cpp; Runs 7a, 8, 9 | Removed unused legacy NLMS encode direction from takx_core library |
| App1-E1 | Fix vacuous header tests in `test_headers_and_seek.cpp` (recompute CRC) | `verified` | `160e413` | takx_malformed_header_and_chunk_rejection; Runs 7a, 8, 9 | Recomputes CRC after each mutation; asserts exact exception message |
| App1-E2 | Container rejection unit tests with valid CRCs | `verified` | `160e413` | container_rejection_with_valid_crcs; Runs 7a, 8, 9 | Unknown chunks, caps, n_samples, footer, SeekTable, TagMeta |
| App1-E3 | Frame-level rejection unit tests (`decode_int_frame` rules) | `verified` | `160e413` | int_frame_level_rejection_rules; Runs 7a, 8, 9 | All spec §§3.1-3.3 frame rejection rules with exact message checks |
| App1-E4 | Known-answer arithmetic unit tests (PARCOR, Levinson, FIR, NLMS, Huber) | `verified` | `160e413, cbfad84` | known_answer_predictor_arithmetic_from_spec; Runs 5, 6, 7a, 8, 9 | Independent Python-generated KATs incl. D4 (2^44, 2^48] Levinson |
| App1-E5 | Direct scalar vs AVX2 differential unit tests | `verified` | `0a9b6c8, 8af10a0` | simd_vs_scalar_differential_all_kernels; Runs 7a, 8, 9 | Direct scalar vs AVX2 differential tests across all kernels |
| App1-E6 | Valid conformance vectors for all missing §§1–3 features | `verified` | `160e413, a84556f` | test_conformance.py (611/611 AVX2 & scalar), reference_decoder.py (162/162); Runs 7a, 8, 9 | 25 valid feature vectors + 16 pinned v2.1.1 vectors (note: no original 2.0.0 binary exists; synthetic legacy-NLMS vector included) |
| App1-E7 | Fix `test_predictors.cpp:159-166` (modes 1–3 with parent on mode 3) | `verified` | `0a9b6c8, df9320f` | nlms_legacy_and_v21_huber_nlms_exact_invertibility; Runs 7a, 8, 9 | Modes 1..3 with parent on mode 3 |
| App1-E8 | `test_conformance.py` exact expected error text check | `verified` | `160e413, a84556f` | test_conformance.py (611/611, 111 invalid), generate_vectors.py (RULE_EXPECTED_KEYWORDS); Runs 7a, 8, 9 | Same as D7: asserts rc == 1 and spec-validated error needle in stderr |
| App1-F1 | Spec line 144: SeekTable cap `count <= 11,184,808` | `closed-spec` | `85f8dcb, fa4cf39` | docs/TAKX_FORMAT.md §2.3, encoder_and_metadata_caps_enforced; Run 7a | Cap 11,184,808; encoder omits SeekTable & clears HasSeekTable |
| App1-F2 | Spec line 116: overflow-free `WaveMeta` check | `closed-spec` | `85f8dcb` | docs/TAKX_FORMAT.md §2.3, reference_decoder.py | Overflow-free WaveMeta subtraction rule |
| App1-F3 | Spec §1.1 & line 386: `/` truncates toward zero | `closed-spec` | `85f8dcb` | docs/TAKX_FORMAT.md §§1.1, 3.5 | Defined truncating integer division / toward zero |
| App1-F4 | Spec lines 343–362, 459: Levinson & LPC overflow rules | `closed-spec` | `85f8dcb, cbfad84` | docs/TAKX_FORMAT.md §§3.4, 3.5, R8.60; Run 6 | Delegated D4 Option (b): exact 128-bit arithmetic; reject Levinson \|a[k]\| > 2^48 & LPC \|v\| > 2^42 |
| App1-F5 | Spec line 383: normative 64-bit `E` in legacy NLMS | `closed-spec` | `85f8dcb, cbfad84` | docs/TAKX_FORMAT.md §3.5 | Delegated D3 Option (a): exact 64-bit unsigned sum normative; 2.0.0 AVX2 break documented |
| App1-F6 | Spec line 62: chunk order, multiplicity & `WaveMeta` placement | `closed-spec` | `85f8dcb, fa4cf39` | docs/TAKX_FORMAT.md §2, guards_for_d15_s1_s5_s8_s12_and_app2_a2; Runs 6, 7a | Chunk order, multiplicity, flag-vs-chunk agreement, WaveMeta before first frame |
| App1-F7 | Spec lines 63, 137: trailing bytes after footer / `FrameBody` | `closed-spec` | `85f8dcb` | docs/TAKX_FORMAT.md §§2, 2.3 | Trailing bytes after footer / FrameBody ignored sequentially; not emitted |
| App1-F8 | Spec lines 78–79: `LossyQuality` & reserved header bytes | `closed-spec` | `85f8dcb` | docs/TAKX_FORMAT.md §2.1 | LossyQuality validated only when Lossy set; reserved bytes ignored |
| App1-F9 | Spec lines 89, 111–112: `ExactFile` reconstruction rule | `closed-spec` | `85f8dcb, fa4cf39` | docs/TAKX_FORMAT.md §§2.3, 6.3, spec_parity_s2_s3_s4_s7_s11; Run 7a | ExactFile head\|\|PCM\|\|tail vs byte-exact synthesized WAV/RF64; S2/S3/S4 reconciled |
| App1-F10 | Spec lines 175–178: range decode without usable SeekTable | `closed-spec` | `85f8dcb, fa4cf39` | docs/TAKX_FORMAT.md §§2, 2.5, guards_for_d15_s1_s5_s8_s12_and_app2_a2; Runs 6, 7a | Linear-scan fallback, scan CRC/type checks, non-seekable behavior (S5/S6 reconciled) |
| App1-F11 | Spec lines 204, 216: Mode 6 edges' `parent`/`child` & planes | `closed-spec` | `85f8dcb` | docs/TAKX_FORMAT.md §3.1 | Mode 6 edges validated on parse, ignored on lifting steps; explicit plane mapping |
| App1-F12 | Spec line 249: `all_zero` other `ch_hdr` bits | `closed-spec` | `85f8dcb` | docs/TAKX_FORMAT.md §3.3 | Bits 1..7 ignored when all_zero == 1 |
| App1-F13 | Spec lines 224, 288–300: ignored bits (`is_direct`, `n_taps==0`, `nbytes` padding) | `closed-spec` | `85f8dcb` | docs/TAKX_FORMAT.md §§3.1, 3.3 | Ignored bits documented explicitly |
| App1-F14 | Spec line 406: `mu_q10`, `T`, `is_cross` definitions | `closed-spec` | `85f8dcb` | docs/TAKX_FORMAT.md §3.5 | mu_q10, T, is_cross lookup definitions added |
| App1-F15 | Spec line 454: progressive fallback wording | `closed-spec` | `85f8dcb` | docs/TAKX_FORMAT.md §3.5 | Progressive fallback covers direct LPC and any subframe with pos > 0 |
| App1-F16 | Spec lines 100, 235: `0x11` rejected in `.takx`; safety limit placement | `closed-spec` | `85f8dcb` | docs/TAKX_FORMAT.md §§2.2, 3.1 | 0x11 explicitly rejected in .takx; safety limit covers both tap cases |
| App1-F17 | Spec line 7: qualify/verify verbatim match claim | `closed-spec` | `85f8dcb, fa4cf39, a84556f` | docs/TAKX_FORMAT.md intro, test_conformance.py (611/611), reference_decoder.py (162/162); Run 7a | Qualified and verified against both C++ and Python reference decoders |

---

## Appendix 2 — TAK-X Format Specification §§4–8

| ID | Requirement Area | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| App2-A1 | Verify PCM MD5 on every full `takc -d` by default | `verified` | `0a9b6c8` | md5_rules_and_crc_before_header_checks; Runs 7a, 8, 9 | opts.verify_md5 = seek_spec.empty() in takc_takx.cpp |
| App2-A2 | Always verify sidecar digests when `.takxc` attached | `verified` | `0a9b6c8, 4d1a96f, 8af10a0` | md5_rules_and_crc_before_header_checks, guards_for_d15_s1_s5_s8_s12_and_app2_a2; Runs 6, 7a, 8, 9 | Sidecar digests verified regardless of main HasMd5 flag |
| App2-A3 | Seek branch frame alignment, continuity & exact sample count | `verified` | `0a9b6c8, 4d1a96f` | range_decode_integrity_and_fallback_and_write_errors; Runs 7a, 8, 9 | Same as App1-A1 |
| App2-B1 | `WaveMeta` subtraction check (main + sidecar) | `verified` | `53d708d` | wavemeta_64bit_wrap_rejected_main_and_sidecar; Runs 7a, 8, 9 | Same as App1-B1 |
| App2-B2 | Sidecar `--seek` chunk skip cap & CRC verification | `verified` | `53d708d` | sidecar_seek_skip_oversized_length_no_hang; Runs 7a, 8, 9 | Rejects unknown/oversized chunks & verifies CRC |
| App2-B3 | Rice quotient limit `q == 4096` accepted | `verified` | `0a9b6c8` | golomb_rice_q_4096_boundary; Runs 7a, 8, 9 | Accepts q == 4096, rejects q >= 4097 |
| App2-B4 | Replace all `std::abs(v) > kSampleSafetyLimit` checks | `verified` | `53d708d` | int64_min_residual_rejected_int_and_float32; Runs 7a, 8, 9 | takx::exceeds_safety_limit() everywhere |
| App2-B5 | 32-bit length wrap checks (`takx_float`, `takx_predictor`, `takx_codec`) | `verified` | `53d708d, 4d1a96f, c2dda42` | length_wrap_32bit_rejected; Runs 5, 6 (Win32 revert), 8 (MSVC Win32), 9 (x64 ASan) | ByteReader subtraction checks verified on Win32 (Linux -m32 ASan CI job paused) |
| App2-B6 | Audio frame CRC verification order vs pseudocode | `verified` | `0a9b6c8, 4d1a96f, 8af10a0` | md5_rules_and_crc_before_header_checks, guards_for_d15_s1_s5_s8_s12_and_app2_a2; Runs 6, 7a, 8, 9 | CRC verified before header checks on audio & sidecar frames (S8) |
| App2-B7 | `inspect_stream` 64 MiB cap for `TagMeta` | `verified` | `0a9b6c8` | range_decode_integrity_and_fallback_and_write_errors; Runs 7a, 8, 9 | Same as App1-B6 |
| App2-B8 | Footer MD5 zeros when `write_md5 == false` | `verified` | `0a9b6c8` | md5_rules_and_crc_before_header_checks; Runs 7a, 8, 9 | Same as App1-B5 |
| App2-D1 | Mode 4 conformance vectors (synthetic labeled clearly) | `verified` | `160e413, df9320f` | synthetic_v2_mode4_mod012_row3_15 (synthetic: true), takx_rans_decode.hpp comment fixed; Runs 7a, 8, 9 | Removed unsupported 100% backwards-compatible header claim; synthetic Mode 4 vector covers mod_mode 0/1/2 & row (3,15) |
| App2-D2 | `decode_residuals_i32` documented as test-only or removed | `verified` | `0a9b6c8` | rans_roundtrip_all_modes_and_edge_lengths; Runs 7a, 8, 9 | Removed silently truncating decode_residuals_i32 |
| App2-D3 | Remove `"TKX1"` acceptance | `verified` | `0a9b6c8` | exact_file_flag_and_tkx1_rejection; Runs 7a, 8, 9 | Same as App1-D1 |
| App2-E1 | Invalid vectors for all 96 §8 rules + bundled sub-conditions | `verified` | `160e413, a84556f` | test_conformance.py (611/611, 111 invalid), reference_decoder.py (162/162); Runs 7a, 8, 9 | Full R8.1-R8.96 + bundled R8.69/R8.74/R8.87/R8.92 sub-conditions with keyword-validated needles |
| App2-E2 | Invalid float vectors (Float32/Float64 mode, `exp_shift`, `mant_tz`, truncation) | `verified` | `160e413, a84556f` | r8_77..r8_81 (13 Float32 & Float64 invalid vectors); Runs 7a, 8, 9 | Full Float32/Float64 coverage incl. exp_shift ±65/±81, mant_tz 25/54, int/tail/hi truncation |
| App2-E3 | Non-zero hybrid correction vector + Float32/64 hybrid + hybrid seek | `verified` | `160e413, a84556f` | hybrid_lossy3, hybrid_float32_lossy2, hybrid_float64_lossy2, hybrid_multiframe_seek; Runs 7a, 8, 9 | Asserts lossy_sha256 != lossless_sha256 on all 4 hybrid vectors |
| App2-E4 | Valid vectors covering all missing §§4–6 features + manifest tags | `verified` | `160e413, a84556f` | test_conformance.py (detect_stream_features); Runs 7a, 8, 9 | Fails if any declared feature disappears on regeneration |
| App2-E5 | Fix vacuous header tests (`test_headers_and_seek.cpp`) | `verified` | `160e413` | takx_malformed_header_and_chunk_rejection; Runs 7a, 8, 9 | Same as App1-E1 |
| App2-E6 | Expanded `test_rans.cpp` unit tests | `verified` | `160e413, a84556f` | rans_exhaustive_edge_and_rejection_cases; Runs 7a, 8, 9 | Mode 3 underrun, Mode 4 scale > 115, exact CHECK_THROWS_CONTAINS on all truncations |
| App2-E7 | Expanded `test_sanitizers.py` (`.takxc`, `.takc`, Float32/64, structured lengths) + libFuzzer | `verified` | `160e413, 7f79453` | sanitizer_fuzz_suite (35/35, 336 streams, san_hits=0), 4 fuzz_corpus_replay_* (456 inputs, N3 verified); Runs 9 & 11 | Added .takc mutations, multi-chunk structured lengths, QOA PCM check, 29 committed seeds (libFuzzer runtime paused with fuzz.yml) |
| App2-E8 | Sidecar rejection unit tests with repaired CRCs | `verified` | `160e413` | sidecar_rejection_with_repaired_crcs; Runs 7a, 8, 9 | All header/footer/alignment/swapped/unknown-chunk checks with valid CRCs |
| App2-F1 | Normative rANS tables (`docs/takx_rans_tables.json` + SHA-256 + check) | `closed-spec` | `85f8dcb` | tools/check_docs.py (check_rans_tables), docs/takx_rans_tables.json; Run 10 | 7,680 values exported & SHA-256 verified against headers & spec |
| App2-F2 | Mode 4 row `(3,15)` slots 4076..4095 triple definition | `closed-spec` | `85f8dcb` | docs/TAKX_FORMAT.md §4.3 | Mode 4 row (3,15) slots 4076..4095 defined as (sym=0, freq=1, bias=0) |
| App2-F3 | Explicit `[shape][lut_idx]` & consistent scale index naming | `closed-spec` | `85f8dcb` | docs/TAKX_FORMAT.md §§4.3, 4.4 | Unified base_scale / scale / lut_idx naming & explicit [shape][lut_idx] |
| App2-F4 | Specify `.takxc` container layout (`WaveMeta`/`SeekTable`/order/caps) | `closed-spec` | `85f8dcb, fa4cf39` | docs/TAKX_FORMAT.md §6.1, spec_parity_s2_s3_s4_s7_s11; Run 7a | .takxc container layout, WaveMeta/SeekTable/TagMeta validation (S2/S3/S7), unknown chunk rejection |
| App2-F5 | Consistent MD5 rules across spec §§6.3, 7, 8 | `closed-spec` | `85f8dcb` | docs/TAKX_FORMAT.md §§1.4, 2.4, 6.4, 7, 8 | Consistent MD5 rules across all spec sections |
| App2-F6 | Overflow-free `WaveMeta` rule in spec line 116 | `closed-spec` | `85f8dcb` | docs/TAKX_FORMAT.md §2.3 | Same as App1-F2 |
| App2-F7 | Float conventions (RNE, modular casts, trailing bytes) | `closed-spec` | `85f8dcb` | docs/TAKX_FORMAT.md §5 | IEEE-754 RNE, modular u32/u64 casts, trailing bytes ignored |
| App2-F8 | Numbered complete §8 rejection checklist + check precedence | `closed-spec` | `85f8dcb, a84556f` | docs/TAKX_FORMAT.md §§8.0-8.7 (R8.1-R8.96), test_conformance.py (611/611); Run 7a | 96 numbered rejection rules + §8.0 normative check precedence |
| App2-F9 | Seek branch in spec §7 / §2.5 | `closed-spec` | `85f8dcb, fa4cf39` | docs/TAKX_FORMAT.md §§2.5, 7 | Complete seek & fallback rules reconciled (S5/S6) |
| App2-F10 | Decoder memory bound & trailing data after footer | `closed-spec` | `85f8dcb, fa4cf39` | docs/TAKX_FORMAT.md §§2, 7, spec_parity_s2_s3_s4_s7_s11; Run 7a | Real decoder memory bounds incl. 268 MiB SeekTable, 2x WaveMeta, and cumulative TagMeta cap (S11) |
| PartB-Ref | Independent Python reference decoder (`tests/reference_decoder.py`) | `verified` | `85f8dcb, fa4cf39, a84556f` | reference_decoder_conformance (162/162 incl. v2.1.1), test_takx.py (11 round-trip cross-checks); Run 7a | Independent pure-Python decoder verified on all conformance vectors, v2.1.1, and fresh multi-format encodes |

---

## Appendix 3 — Product Claims, CLI, I/O, TAK 2.3.3 Compat & Licensing

| ID | Requirement Area | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| App3-A1 | Install license files (`LICENSE`, `LICENSE-LGPL-2.1`, `NOTICE`) + MIT component split | `verified` | `bc90b58` | cmake --install --component takx_mit (0 LGPL files, LICENSE+NOTICE present), find_package; Run 12 | MIT/LGPL install split & license installation verified locally (CI consumer matrix paused) |
| App3-A2 | Document CLI exit codes (`0` / `1`) in README + `--help` + tests | `verified` | `4caec89, df9320f` | README.md, takc.cpp (--help), test_tak_compat_extended.py (97/97), takdecomp_matrix.sh (69/69); Runs 7a & 7b | Exit codes 0/1 documented in README and --help and asserted in tests |
| App3-A3 | `docs/TAK_FORMAT.md`: "Extensions written by this implementation" | `closed-spec` | `4caec89, 3b620d6` | docs/TAK_FORMAT.md, takdecomp_matrix.sh (69/69); Run 7b | Documents TKST, 43-byte TAKC, -lossy, encoder limits, and local Takc.exe 2.3.3 verification |
| App3-A4 | Print APEv2 tags in `do_file_info` for `.tak` | `verified` | `4caec89` | test_multiformat.py (61/61, -fi base16.tak asserts Test Artist); Run 7a | do_file_info prints extracted APEv2 tags |
| App3-A5 | README: "IMA-ADPCM read/write, MS-ADPCM read, WAV only" | `closed-spec` | `4caec89` | README.md | Format matrix states IMA-ADPCM read/write, MS-ADPCM read (WAV only) |
| App3-B1 | Reject `ch > 32` before IMA-ADPCM decode (`pcm_containers.cpp:356`) | `verified` | `53d708d` | io_containers_memory_safety_and_hangs; Runs 7a, 8, 9 | Checked ch > 32 at fmt parse |
| App3-B2 | Reject RF64 `ds64` data size exceeding file size (`pcm_containers.cpp:307-310`) | `verified` | `53d708d` | io_containers_memory_safety_and_hangs; Runs 7a, 8, 9 | Rejects ds64_data_sz > remaining |
| App3-B3 | Validate WAV/Wave64/CAF `channels`, `bps`, `block_align`, tags | `verified` | `53d708d` | io_containers_memory_safety_and_hangs; Runs 7a, 8, 9 | Validated WAV/Wave64/CAF channels, bps, block_align, tags |
| App3-B4 | Reject `ch == 0` on G.711 WAV (`pcm_containers.cpp:343-346`) | `verified` | `53d708d` | io_containers_memory_safety_and_hangs; Runs 7a, 8, 9 | Rejected ch == 0 on G.711 WAV |
| App3-B5 | Cap `reserve()` in `native_flac.cpp:400` and `native_qoa.cpp:73` | `verified` | `53d708d` | io_containers_memory_safety_and_hangs; Runs 7a, 8, 9 | Capped reserve() in native_flac.cpp & native_qoa.cpp |
| App3-B6 | Fix GCC `-Warray-bounds` (`seek_index.hpp`) & enforce `-Werror`/`/WX` | `verified` | `53d708d, 4b13ec7, c2dda42, 5aa5ab1` | Run 15 (CI 48176528519: 0 warnings across all 7 targets with -DTAKX_WERROR=ON) | Same as A3-01 |
| App3-B7 | Split `simd_dot.hpp` (MIT -> `include/takx/simd_primitives.hpp`, TAK -> LGPL) | `verified` | `bc90b58, 0cb571d` | tools/check_docs.py (check_mit_library_purity), NOTICE §3 FFmpeg comparison table; Run 10 & Run 12 | simd_primitives.hpp MIT, simd_dot.hpp restored to LGPL-2.1-or-later; side-by-side comparison in NOTICE |
| App3-B8 | Align `.tak` `-t` vs `-md5` documentation (`README.md`, `--help`) | `verified` | `4caec89, 4d1a96f, df9320f` | README.md, takc.cpp (--help), test_tak_compat_extended.py (97/97), takdecomp_matrix.sh (69/69); Runs 7a & 7b | Same as D21 |
| App3-B9 | Non-zero exit on declined / non-interactive overwrite prompt (`takc.cpp:579`) | `verified` | `4caec89` | takdecomp_matrix.sh (69/69), test_tak_compat_extended.py (97/97); Runs 7a & 7b | Exits 1 and preserves destination on declined/non-interactive overwrite prompt |
| App3-B10 | Reject non-TAK output extension in encode mode unless `-tak`/`-x` explicit | `verified` | `4caec89` | takdecomp_matrix.sh (69/69), test_tak_compat_extended.py (97/97); Runs 7a & 7b | Rejects non-TAK output extension in encode mode unless -tak/-x explicit |
| App3-B11 | Fix `takc --seek=... in.tak out.takx` (`check_md5 = seek_spec.empty()`) | `verified` | `4caec89` | test_tak_compat_extended.py (--seek=1000:5000); Run 7a | Skips full-stream MD5 on partial range cross-transcode |
| App3-B12 | Atomic temp-file / cleanup guard on every output path | `verified` | `4caec89, 4d1a96f, d9fd543, 687b8c4` | file_cleanup_guards_no_use_after_scope_on_failure, test_tak_compat_extended.py (N2 -ihs + <out>.tmp); Runs 6 (revert), 7a, 8, 9 | Same as D10 / N2 |
| App3-B13 | Unify `-tn` max across code, `--help`, and README | `verified` | `4caec89` | test_tak_compat_extended.py (97/97), takc.cpp, README.md; Run 7a | Unified -tn max to 0/Auto/Max or 1..64 |
| App3-B14 | `write_raw_stream` int/float conversion or clean rejection + `.ulaw`/`.alaw` rule | `verified` | `4caec89` | test_tak_compat_extended.py (--raw=44100:2:f32le, .ulaw guard); Run 7a | write_raw_stream converts int/float; raw .ulaw/.alaw requires --raw |
| App3-B15 | Align `.takx` -> `.tak` pre-check (`1..6 ch`, `6000..192000 Hz`) | `verified` | `4caec89` | test_tak_compat_extended.py (8-ch .takx -> .tak); Run 7a | Reports actual TAK 2.3.3 1..6 ch / 6..192 kHz encoder limits |
| App3-B16 | Unify `--max-decode-taps` range across help, parser, error | `verified` | `4caec89` | test_tak_compat_extended.py (--max-decode-taps); Run 7a | Unified to 0 (preset default) or 4..256 |
| App3-B17 | Fix `docs/EXPERIMENTS.md` arithmetic/coverage/historical function names | `closed-spec` | `103d747, 3b620d6` | tools/check_docs.py (recomputes E001, E008, E010), docs/EXPERIMENTS.md; Run 10 | Fixed arithmetic/coverage/historical function names and carry-over claim |
| App3-B18 | Fix `docs/TAK_FORMAT.md:44` ("50 coding modes + mode 0") | `closed-spec` | `4caec89` | docs/TAK_FORMAT.md | Updated mode count wording and removed evaluative phrasing |
| App3-B19 | Fix `NOTICE` & `README` SPDX wording + copyright lines + QOA MIT copyright | `verified` | `bc90b58, 4caec89, 7f79453, 0cb571d` | tools/check_docs.py (check_spdx), NOTICE, native_qoa.cpp, fuzz.yml; Run 10 | QOA MIT copyright, exact takx_psycho.cpp first commit (3a662e8), fixed NOTICE:86/93, SPDX on fuzz.yml |
| App3-B20 | Clarify README `--extended` verification & threading notes | `closed-spec` | `4caec89, 7311ced, 3b620d6` | README.md, docs/assets/benchmark_extended.json; Run 10 | Table 3 generated directly from tools/benchmark.py --extended --json; threading notes accurate |
| App3-C1 | `benchmark.py` TAK 2.3.3 column from real attempt instead of stub | `verified` | `103d747, 3b620d6` | tools/benchmark.py --extended --json (7/7 probed & verified bit-exact); benchmark_221.log, Run 10 | Real TAK 2.3.3 encode+decode attempt instead of stub |
| App3-C2 | `benchmark.py` FLAC/WavPack real attempt + lossless verification + JSON output | `verified` | `103d747, 0cb571d, 3b620d6` | docs/assets/benchmark_{synthetic,extended}.json written directly by tools/benchmark.py --json, verified by check_docs.py; Run 10 | Native benchmark.py writer schema enforced by check_docs.py; seeded anoisesrc=seed=42 reproducible |
| App3-D1 | Wire or remove unreferenced `FrameEncoder` | `verified` | `4caec89, 4d1a96f` | tak233_frame_encoder_roundtrip_and_validation, test_tak_compat_extended.py (D5); Runs 6 (revert), 7a, 8, 9 | FrameEncoder wired with unconditional corr_cfg.frame_size_limit = frame_samples |
| App3-D2 | Remove stale `verify_lossy_encoded` declaration (`takc_cli.hpp:204`) | `verified` | `4caec89` | src/cli/takc_cli.hpp, 49/49 clang-tidy clean; Run 10 | Removed stale verify_lossy_encoded declaration |
| App3-E1 | Expand `test_sanitizers.py` seeds & structured mutants + libFuzzer targets | `verified` | `160e413, 7f79453` | Same as App2-E7 & N3 (Runs 9 & 11) | 35/35 sanitizer checks (336 streams, san_hits=0) + 456 corpus replays incl. 29 committed seeds |
| App3-E2 | TAK 2.3.3 `--seek` tests (`-st`, sync-search, hybrid `.tak`+`.takc`) | `verified` | `103d747, 8af10a0` | test_tak_compat_extended.py (97/97 incl. -st, sync-search, hybrid seek); Run 7a | TAK 2.3.3 --seek verified across all paths |
| App3-E3 | Reference `Takc.exe` check on `-st` & `-lossy3` main stream | `verified` | `103d747` | takdecomp_matrix.sh (69/69 against pinned Reference Takc.exe 2.3.3); Run 7b | Takc.exe -t & -d accept -st (TKST), -lossy3, and -p5 with bit-exact PCM |
| App3-E4 | TAK 2.3.3 thread determinism tests (`-tn1`, `-tn4`, `-tn8`) | `verified` | `103d747` | test_tak_compat_extended.py (-tn1/-tn4/-tn8); Run 7a | Byte-identical .tak encode and .wav decode across thread counts |
| App3-E5 | Non-zero hybrid conformance vector assertion | `verified` | `160e413` | test_conformance.py (611/611); Runs 7a, 8, 9 | Same as App2-E3 |
| App3-E6 | Presets `-p0e`..`-p4m`, `-pMax`, `-p5` round-trip tests | `verified` | `103d747, 8af10a0` | test_tak_compat_extended.py (97/97, all 17 presets); Run 7a | All 17 presets round-tripped in TAK 2.3.3 & TAK-X with explicit [SKIP] when Takc.exe absent |
| App3-E7 | Missing CLI option tests (`--in-format`, `-fsl#`, `-wm46`, `-c`, `-noc`, tags, 8/32-bit) | `verified` | `103d747, df9320f` | test_tak_compat_extended.py (97/97 incl. -wm46 header cap & 8/32-bit); Run 7a | All CLI options verified |
| App3-E8 | `test_multiformat.py:389` explicit SKIP/fail when FFmpeg encoder missing | `verified` | `103d747` | test_multiformat.py (61/61, SKIP=0 with ffmpeg 9.0.2); Run 7a | Prints explicit [SKIP] and tracks SKIP= count when FFmpeg encoder missing |
| App3-E9 | `TAKX_DISABLE_SIMD` scalar x86 verification mode | `verified` | `0a9b6c8` | simd_vs_scalar_differential_all_kernels, conformance_vectors under TAKX_DISABLE_SIMD=1 (611/611); Run 7a | Runtime env & API scalar switch verified |
| App3-E10 | `UBSAN_OPTIONS=halt_on_error=1` on unit tests in sanitizer job | `verified` | `4b13ec7` | Run 15 (CI 48176528519: Linux ASan + UBSan Fuzzing with UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 7/7 PASS) | Verified live in CI sanitizer job |
| App3-E11 | QOA full-scale square wave encode test & `int64_t` overflow fix | `verified` | `53d708d, 7f79453` | io_containers_memory_safety_and_hangs, test_sanitizers.py QOA PCM assertion; Runs 7a, 8, 9 | native_qoa.cpp:173 promoted to int64_t; full-scale square-wave PCM verified |
| App3-F1 | Public header docs (`takx_codec.hpp`, `audio_transcoder.hpp`: throws, cleanup, threads, ABI) | `closed-spec` | `4caec89` | include/takx/takx_codec.hpp, include/tak_io/audio_transcoder.hpp | Documented exceptions, atomic cleanup, thread safety, static-lib ABI policy |
| App3-F2 | Complete README CLI table (incl. TAK-X no-ops) | `closed-spec` | `4caec89` | README.md | Complete CLI table incl. TAK-X no-ops |
| App3-F3 | README format matrix notes (to/from TAK/TAK-X, in-memory, TAK limits) | `closed-spec` | `4caec89` | README.md | Format matrix notes incl. scope, in-memory transcode, TAK limits |
| App3-F4 | `SECURITY.md` non-absolute wording | `closed-spec` | `53d708d, 3b620d6` | SECURITY.md | Same as A1-11 |
| App3-F5 | `EXPERIMENTS.md:581` define "bit-identical" as decoded PCM | `closed-spec` | `103d747` | docs/EXPERIMENTS.md | Defines bit-identical as decoded PCM; same as App3-B17 |
| App3-Misc-1 | Fixture provenance script (`tests/regenerate_ref_fixtures.py`) & `NOTICE` evidence table | `verified` | `bc90b58, df9320f, 0cb571d` | regenerate_ref_fixtures.py --verify-only (11/11), NOTICE, tests/fixtures/README.md; Runs 7a, 7b, 10 | Pinned Takc.exe SHA-256; all 11 ref .tak regenerated from MIT WAVs preserving D17 edge cases |
| App3-Misc-2 | Deterministic stream-hash manifest & `llvm-cov` coverage reporting + README drift check | `verified` | `103d747, 6e7279f, 3b620d6` | stream_hash_manifest (82/82 Runs 7a & 8), llvm-cov Run 11 (13/13 CTest: 89.67% lines / 95.17% funcs / 87.24% regions / 77.61% branches; takx_core 96.37% lines), coverage_summary.json, check_docs.py; Runs 4, 7a, 8, 10, 11 | Stream-hash manifest verified across Clang x64 & MSVC x64/x86; fresh 2.2.1 coverage measured locally & drift-checked |
| App3-Misc-3 | Windows `SearchPathW` & UTF-8 CLI (`wmain` + manifest), README polish (<90w intro + badges + macOS x64), neutral comments, `trace.hpp` path | `verified` | `4caec89, df9320f, 0cb571d, 3b620d6` | test_tak_compat_extended.py (UTF-8), tools/check_docs.py (promotional phrases), ffmpeg_bridge.cpp; Runs 7a, 8, 10 | SearchPathW, UTF-8 CLI across MSVC/Clang/MinGW, <90w README intro, neutral comments, trace.hpp path |
| App3-Misc-4 | Pure-move split of `takx_rans.hpp`, `tak_encoder.cpp`, `takx_codec.cpp` | `verified` | `10dd280, 6e7279f` | Run 4 (31a6b3b vs fix/2.2.1: 88/88 TAK-X + 30/30 TAK 2.3.3 identical), Runs 7a & 7b (2,007 TAK 2.3.3 checks PASS) | Content-preserving split proven byte-identical across TAK-X and TAK 2.3.3 |
| A12-Release | Prepare `2.2.0` (`version.hpp`, `CHANGELOG.md` Security & spec notes, `README.md`, `check_docs.py --tag v2.2.0`) | `verified` | `3b620d6` | tools/check_docs.py --tag v2.2.1, Runs 7a-12 on clean 3b620d6, docs/VERIFICATION.md | v2.2.0 left unpublished; v2.2.1 locally built, verified, packaged with SHA-256 hashes, and ready for tag & GitHub release |
