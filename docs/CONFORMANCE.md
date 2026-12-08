# TAKX Audio Codec — 2.2.x Conformance & Hardening Ledger

This ledger tracks every work item across the 2.2.0 / 2.2.1 security, conformance, and hardening programme (Part A §§1–12, Appendices 1–3, and Round 1 / Round 2 review defects `D1`–`D22`, `S1`–`S12`, and `N1`–`N9`). It is updated in the same commit as every code, test, or specification change.

## Status Legend (Rule 14)

- **`open`**: Not yet implemented or incomplete (partial / defective / missing guard or fix).
- **`implemented`**: Code or test landed on `fix/2.2.1`, awaiting recorded clean-tree run and/or Rule 15 revert check in `docs/VERIFICATION.md`.
- **`verified`**: A recorded run in `docs/VERIFICATION.md` on a clean commit containing the change passed a guarding test proven (via Rule 15 revert check or recorded failure) to fail when the change is reverted.
- **`closed-spec`**: Specification or documentation corrected under Rule 11, backed by vectors/streams or code inspection.
- **`owner-decision`**: Delegated owner decision recorded in `docs/VERIFICATION.md` under `Owner decisions (delegated)`, pending final implementation/verification where applicable.

> Note: All 12 rows previously marked `"Closed (verified)"` on `4d1a96f` without a recorded run in `docs/VERIFICATION.md` were downgraded on `fix/2.2.1` to `implemented` or `open` until backed by recorded clean-tree runs and Rule 15 revert checks.

## Summary Totals (Interim — Re-Audited Row-by-Row During `fix/2.2.1`)

| Section / Appendix | Total Items | `verified` | `implemented` | `closed-spec` | `owner-decision` | `open` |
|---|---:|---:|---:|---:|---:|---:|
| Part A §1 (Memory Safety & Hangs) | 11 | 0 | 6 | 0 | 0 | 5 |
| Part A §2 (Decode Correctness & SIMD Parity) | 9 | 0 | 5 | 0 | 1 | 3 |
| Part A §3 (Build Warnings, Gating & CI) | 8 | 0 | 5 | 0 | 0 | 3 |
| Appendix 1 (Spec §§1–3: Container & Integer Frames) | 39 | 0 | 13 | 10 | 4 | 12 |
| Appendix 2 (Spec §§4–8 & Part B Ref Decoder) | 33 | 0 | 16 | 6 | 0 | 11 |
| Appendix 3 (Product Claims, CLI, I/O, Compat, Licensing & Release) | 50 | 0 | 25 | 7 | 0 | 18 |
| **Programme Subtotal** | **150** | **0** | **70** | **23** | **5** | **52** |
| Review Defects (`D1`–`D22`) | 22 | 0 | 5 | 0 | 1 | 16 |
| Spec/Code Mismatches (`S1`–`S12`) | 12 | 0 | 4 | 0 | 0 | 8 |
| Round-2 New Defects (`N1`–`N9`) | 9 | 0 | 1 | 0 | 0 | 8 |

---

## Round 1 & Round 2 Review Tracking (`D1`–`D22`, `S1`–`S12`, `N1`–`N9`)

### Defects `D1`–`D22`

| ID | Defect | Status | Commit | Guard / Verification Record | Notes |
|---|---|---|---|---|---|
| D1 | 33 CRLF text files & `.gitattributes` + `i/crlf` check | `implemented` | `6c854c8`, `4d1a96f` | `tools/check_docs.py` (`check_line_endings`) | Awaiting clean final `check_docs.py` run |
| D2 | Restored `v2.1.1` vectors + secondary hardening (`N4`, `N5`) | `implemented` | `4d1a96f`, `fix/2.2.1` | `tests/test_conformance.py` (`v2.1.1/*` incl. `.takxc` & seek), `tests/reference_decoder.py` | Renamed 6 colliding vectors (`v22_*`), refused `v2_1_1/` overwrite, fail-if-missing guard, exercised `.takxc` + seek |
| D3 | Legacy 64-tap NLMS exact 64-bit `E` & compatibility note | `implemented` | `0a9b6c8`, `b1c2ff6` | `simd_vs_scalar_differential_all_kernels`, `docs/TAKX_FORMAT.md` §3.5 | Delegated Option (a) recorded; `2.0.0` AVX2 legacy-stream break documented in spec §3.5 |
| D4 | `expand_parcor_levinson` raise bound `2^44` -> `2^48` + KAT | `verified` | `cbfad84` | `known_answer_predictor_arithmetic_from_spec` (`q30`/`q31`), Runs 5 & 6 (revert-confirmed) | Delegated Option (b): bound raised to `2^48` in code, spec, `reference_decoder.py`, and manifest |
| D5 | Hybrid TAK 2.3.3 `FrameEncoder` frame size mismatch | `verified` | `4d1a96f` | `test_tak_compat_extended.py` (8-bit 96 kHz `-p4 -lossy2 -c`), Runs 2 & 6 (revert-confirmed) | Unconditional `corr_cfg.frame_size_limit = frame_samples` |
| D6 | `31a6b3b` vs HEAD byte comparison + FP contraction + manifest | `verified` | `6e7279f` | Run 4 (`88/88` TAK-X + `30/30` TAK 2.3.3 byte-identical), Run 5 (MSVC Win32 `82/82` PASS) | `-ffp-contract=off`, `/fp:precise`, `-msse2 -mfpmath=sse`; all 7 TAK-X presets incl. `-pMax` |
| D7 | Conformance error needles (`R8.28`, `R8.93`, float/R8 gaps) | `implemented` | `fix/2.2.1` | `generate_vectors.py` (`RULE_EXPECTED_KEYWORDS`), `test_conformance.py` (111 invalid vectors) | Dropped `/` truncation heuristic; CLI `--seek` reaches `decode_stream` (`R8.27`/`R8.28`); added 15 `App2-E1`/`App2-E2` vectors |
| D8 | Fuzz infrastructure (`fuzzer-no-link`, corpus, `N3` pairs, mutator) | `implemented` | `4d1a96f`, `fix/2.2.1` | `fuzz_corpus_replay_{takx,takxc,tak,io}`, `tests/fuzz/corpus/`, `sanitizer_fuzz_suite` (35/35, 336 streams) | Added `-fsanitize=fuzzer-no-link` on libs, CRC-repairing `LLVMFuzzerCustomMutator` for `takx`/`takxc`, 29 committed seeds incl. 5 `.takx`+`.takxc` pairs |
| D9 | 32-bit length wrap tests (`0xFFFFFFFF`, `0x40000001`) on Win32 | `verified` | `4d1a96f`, `c2dda42` | `length_wrap_32bit_rejected`, Runs 5 & 6 (32-bit MSVC Win32 PASS + revert-confirmed) | Real 32-bit Win32 `size_t` verified & revert-confirmed |
| D10 | Atomic temp output on all paths (incl. `.tak` decode) | `verified` | `4d1a96f`, `d9fd543`, `687b8c4` | `file_cleanup_guards_no_use_after_scope_on_failure`, `test_tak_compat_extended.py` (N2 `-ihs` + `<out>.tmp`), Run 6 (revert-confirmed) | All output paths use unique sibling temp files + atomic replace |
| D11 | MS-ADPCM signed overflow & FFmpeg upper clamp (`N6`) | `verified` | `4d1a96f`, `d9fd543` | `io_containers_memory_safety_and_hangs` (exact FFmpeg samples), Runs 5 & 6 (UBSan revert-confirmed) | Aligned upper `delta` clamp to FFmpeg `INT_MAX / 768` (`2796202`), verified bit-exact vs FFmpeg 9.0.2 |
| D12 | Non-PR workflow concurrency (`github.run_id`) | `implemented` | `fix/2.2.1` | `.github/workflows/{ci,matrix_compat,codeql,fuzz}.yml` | Groups non-PR runs by `github.run_id` so rapid pushes to `main` never cancel queued runs |
| D13 | QOA trailing bytes (1–7 bytes accepted) | `verified` | `4d1a96f` | `io_containers_memory_safety_and_hangs`, Runs 1, 3, 5, 6 (revert-confirmed) | Stops cleanly when `< 8` bytes remain or `total_samples` reached |
| D14 | `HasSeekTable` on unseekable/stdout & header patch check | `implemented` | `fix/2.2.1` | `src/takx/takx_encode.cpp`, `docs/TAKX_FORMAT.md` §2.3 | Propagates header-patch write failures; spec clarifies `SeekTableOffset == 0` is authoritative on non-seekable streams |
| D15 | Sidecar MD5 check under `--seek` when `HasMd5` clear | `verified` | `4d1a96f`, `8af10a0` | `guards_for_d15_s1_s5_s8_s12_and_app2_a2`, Runs 5 & 6 (revert-confirmed) | Compares `LossyMD5` when `HasMd5` set or footer digest non-zero |
| D16 | Sanitizer mutation counts restored (40/25/25) | `implemented` | `4d1a96f` | `sanitizer_fuzz_suite` (320 streams) | Passed Runs 1 & 3 (34/34, 320 streams, `san_hits=0`) |
| D17 | Fixture edge cases (`odd.tak`, `head.tak`, `tail2.tak`) | `implemented` | `fix/2.2.1` | `tests/regenerate_ref_fixtures.py` (`verify_fixture_properties`), `test_tak_compat_extended.py` | Restored odd 1-byte WAV footer (`odd.tak`) and 20-sample partial final frames (`head.tak`/`tail2.tak`) from MIT synthetic WAVs via pinned `Takc.exe` |
| D18 | `takdecomp_matrix.sh` `$REF` + E6 explicit `[SKIP]` | `implemented` | `4d1a96f`, `fix/2.2.1` | `takdecomp_matrix.sh`, `test_tak_compat_extended.py` | `$REF` fixed; E6 prints `[SKIP]` when absent and tests all 17 presets when `Takc.exe` present |
| D19 | Windows UTF-8 across toolchains & console CP restore | `implemented` | `fix/2.2.1` | `src/cli/takc.cpp`, `src/cli/takc_utf8.rc`, `CMakeLists.txt`, `test_tak_compat_extended.py` | Unified `GetCommandLineW`+`CommandLineToArgvW` UTF-8 argv + `ConsoleCpGuard` CP restore + manifest embedded on MSVC, Clang-MSVC, and MinGW |
| D20 | `release.yml` tag-push-only & latest workflow run check | `implemented` | `4d1a96f` | `.github/workflows/release.yml` | Checked by reading (Actions disabled) |
| D21 | `-md5` help, dead `check_md5` param, `.tak` vs `.takx` rule | `implemented` | `4d1a96f`, `b1c2ff6`, `fix/2.2.1` | `takc.cpp`, `takc_takx.cpp`, `test_tak_compat_extended.py` | Delegated Option (a): kept `.tak -t` matching `Takc.exe`; removed dead `check_md5` param from `do_takx_decode` |
| D22 | `.clang-tidy` enable widening checks & clean all TUs | `implemented` | `7311ced`, `fix/2.2.1` | `.clang-tidy`, `run_tidy.py` (49/49 TUs clean with `--warnings-as-errors='*'`) | Re-enabled `bugprone-implicit-widening-of-multiplication-result` & `bugprone-misplaced-widening-cast` and fixed all 239 findings |

### Specification vs Code Mismatches `S1`–`S12`

| ID | Mismatch | Status | Commit | Guard / Verification Record | Notes |
|---|---|---|---|---|---|
| S1 | Main `WaveMeta` after first `AudioFrame` ignored deterministically | `verified` | `4d1a96f`, `8af10a0` | `guards_for_d15_s1_s5_s8_s12_and_app2_a2` (`-tn1` & `-tn4`), Runs 5 & 6 (revert-confirmed) | Guarding test passed & revert-confirmed |
| S2 | `.takxc` `WaveMeta` precedence with fallback to `.takx` `WaveMeta` | `implemented` | `fix/2.2.1` | `spec_parity_s2_s3_s4_s7_s11`, `tests/reference_decoder.py` | Delegated Option (a): `.takxc` `WaveMeta` wins when present, else falls back to `.takx` `WaveMeta` |
| S3 | `.takxc` `WaveMeta` with `head_len == 0` | `implemented` | `fix/2.2.1` | `spec_parity_s2_s3_s4_s7_s11`, `tests/reference_decoder.py` | Tracks `has_corr_wave_meta` boolean so `head_len == 0` matches `.takx` behavior |
| S4 | RIFF/RF64 choice vs advisory `TotalSamples` + spec header bytes | `implemented` | `fix/2.2.1` | `spec_parity_s2_s3_s4_s7_s11`, `docs/TAKX_FORMAT.md` §2.3 | Preserves initial RIFF/RF64 header size on patch and documents synthesized header byte-for-byte |
| S5 | Corrupt CRC-valid `SeekTable` fallback on `--seek` | `verified` | `4d1a96f`, `8af10a0` | `guards_for_d15_s1_s5_s8_s12_and_app2_a2`, Runs 5 & 6 (revert-confirmed) | Guarding test passed & revert-confirmed |
| S6 | Spec contradiction (`:75` vs `:209` metadata validation on seek) | `closed-spec` | `fix/2.2.1` | `docs/TAKX_FORMAT.md` §§2, 2.5 | Reconciled sequential payload validation vs `--seek` CRC/type skip & SeekTable linear fallback |
| S7 | Validate later `.takxc` `WaveMeta`/`TagMeta`/`SeekTable` payloads | `implemented` | `fix/2.2.1` | `spec_parity_s2_s3_s4_s7_s11`, `tests/reference_decoder.py` | Validates later `.takxc` metadata payloads in both C++ and Python reference decoder |
| S8 | Verify `CorrFrame` CRC before `< 12` size check under `--seek` | `verified` | `4d1a96f`, `8af10a0` | `guards_for_d15_s1_s5_s8_s12_and_app2_a2`, Runs 5 & 6 (revert-confirmed) | Guarding test passed & revert-confirmed |
| S9 | Spec `gi == 0` clamp wording (`docs/TAKX_FORMAT.md`) | `closed-spec` | `fix/2.2.1` | `docs/TAKX_FORMAT.md` §3.5 | Clarified `gi == 0` skips prediction and `RangeClamp` matching C++ & Python reference decoder |
| S10 | `HasSeekTable` on stdout / failed header patch | `implemented` | `fix/2.2.1` | `src/takx/takx_encode.cpp`, `docs/TAKX_FORMAT.md` §2.3 | Tied to `D14` |
| S11 | Spec memory bound + cap `TagMeta` accumulation | `implemented` | `fix/2.2.1` | `spec_parity_s2_s3_s4_s7_s11`, `docs/TAKX_FORMAT.md` §7 | Enforced cumulative 65,536-key / 64 MiB `TagMeta` cap and stated real memory bounds incl. 268 MiB SeekTable & 2x WaveMeta |
| S12 | Lossy int sample range check on `--seek` hybrid path | `verified` | `4d1a96f`, `8af10a0` | `guards_for_d15_s1_s5_s8_s12_and_app2_a2`, Runs 5 & 6 (revert-confirmed) | Guarding test passed & revert-confirmed |

### Round-2 New Defects `N1`–`N9`

| ID | Defect | Status | Commit | Guard / Verification Record | Notes |
|---|---|---|---|---|---|
| N1 | Stack use-after-scope UB in 3 file cleanup guards | `implemented` | `3e6c372` | `file_cleanup_guards_no_use_after_scope_on_failure` (Run 3 ASan+UBSan 7/7 PASS) | Code + test landed and passed Run 3; review notes Windows Clang SEH ASan limitation |
| N2 | Hollow D10 CLI test (`test_tak_compat_extended.py:470-481`) | `verified` | `687b8c4` | `test_tak_compat_extended.py` (`-ihs` incomplete trailing sample), `file_cleanup_guards_no_use_after_scope_on_failure`, Run 6 (revert-confirmed) | Confirmed failing on revert (sentinel clobbered) & passing with D10 |
| N3 | Hollow `fuzz_corpus_replay_takxc` (no concatenated pairs) | `implemented` | `fix/2.2.1` | `tests/fuzz/corpus/takxc/` (5 concatenated `.takx`+`.takxc` pairs), `fuzz_corpus_replay_takxc` | Replays real Int16/Float32/Float64 hybrid pairs + crafted sidecar regressions |
| N4 | Silent skip when `v2_1_1/` missing; sidecar & seek unchecked | `implemented` | `fix/2.2.1` | `tests/test_conformance.py`, `tests/reference_decoder.py` | Fails when `v2_1_1/manifest.json` absent; exercises `v2.1.1` `.takxc` (`-c`/`-noc`) & `seek_range` |
| N5 | `generate_vectors.py` lacks overwrite guard & reuses `v2.1.1` names | `implemented` | `fix/2.2.1` | `tests/conformance/generate_vectors.py` | Refuses `v2_1_1/` writes + snapshots before/after; renamed 6 diverging vectors to `v22_*` |
| N6 | MS-ADPCM `delta` upper clamp vs FFmpeg undocumented | `verified` | `d9fd543` | `pcm_containers.cpp`, `io_containers_memory_safety_and_hangs`, Runs 5 & 6 | Matched FFmpeg `INT_MAX / 768` and verified bit-exact sample output against FFmpeg 9.0.2 |
| N7 | `v2.2.0` tagged without recorded run | `open` | `b1c2ff6` | Left `v2.2.0` untouched; releasing `v2.2.1` after full recorded verification | Delegated decision #1 |
| N8 | Process discipline (small commits, Rule 15 revert checks, CHANGELOG) | `open` | — | Tracked across `fix/2.2.1` | Ongoing until final release |
| N9 | README Build & Test badge reflects last CI run (`31a6b3b`) | `open` | — | Pending README update in claims scrub | Open |


---

## Part A — Code Review, Process, Licensing & Documentation

### §1. Memory Safety & Hangs on Untrusted Input

| ID | Requirement / Defect | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| A1-01 | `WaveMeta` 64-bit wrap heap over-read (`takx_codec.cpp:2127`, `:1958`) | `implemented` | `53d708d` | `wavemeta_64bit_wrap_rejected_main_and_sidecar` | Subtraction check via `ByteReader` |
| A1-02 | IMA-ADPCM stack overflow (`pcm_containers.cpp:374`, `ch > 32`) | `implemented` | `53d708d` | `io_containers_memory_safety_and_hangs` | Reject `ch == 0 \|\|ch > 32` at `fmt ` parse |
| A1-03 | RF64 `ds64` heap over-read (`pcm_containers.cpp:307-308`) | `implemented` | `53d708d` | `io_containers_memory_safety_and_hangs` | Reject `ds64_data_sz > remaining` |
| A1-04 | AIFF `SSND` 32-bit offset wrap (`pcm_containers.cpp:640`) | `implemented` | `53d708d` | `io_containers_memory_safety_and_hangs` | Check `offset <= body.size() - 8u` via `ByteReader` |
| A1-05 | Unvalidated WAV/Wave64/CAF `block_align`/`bps` & G.711 div-by-zero | `implemented` | `53d708d` | `io_containers_memory_safety_and_hangs` | Validate layout & reject unknown tags / `ch == 0` |
| A1-06 | Infinite loops: Wave64 `pos + adv` wrap & sidecar `--seek` skip | `implemented` | `53d708d` | `sidecar_seek_skip_oversized_length_no_hang`, `io_containers_memory_safety_and_hangs` | Subtraction advance; cap & CRC-verify sidecar skip |
| A1-07 | 32-bit length wraps (`takx_predictor`, `takx_float`, `takx_codec`, `seek_index`) | `open` | `53d708d` | `length_wrap_32bit_rejected` | `ByteReader` subtraction checks & `seek_index` division check |
| A1-08 | Unbounded allocations (`native_flac.cpp`, `native_qoa.cpp`, ADPCM, TAK-X chunk reads) | `implemented` | `53d708d`, `fix/2.2.1` | `io_containers_memory_safety_and_hangs` (FLAC, QOA, IMA-ADPCM, truncated 256 MiB TAK-X) | Slab-bounded `read_chunk_payload` (64 KiB slabs) across all TAK-X chunk reads + FLAC/QOA/ADPCM caps |
| A1-09 | Signed overflow (`std::abs(INT64_MIN)`, Levinson, scalar LPC, FLAC FIXED/LPC, QOA enc, MS-ADPCM) | `open` | `53d708d` | `int64_min_residual_rejected_int_and_float32`, `levinson_and_dense_lpc_signed_overflow_safe`, `io_containers_memory_safety_and_hangs` | `exceeds_safety_limit()` + `takx::Int128` + `\|a[j]\|<= 2^44` + MS-ADPCM `int64_t` / clamped `delta` |
| A1-10 | Unified bounds-checked reader (`include/takx/byte_reader.hpp`) | `open` | `53d708d` | `byte_reader_and_int128_arithmetic` | Adopted across `src/takx` & `src/io` |
| A1-11 | `SECURITY.md` absolutes replaced with enforced checks & tested coverage | `open` | `53d708d` | `SECURITY.md` | Documented accurately |

### §2. Decode Correctness & SIMD Parity

| ID | Requirement / Defect | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| A2-01 | Legacy 64-tap NLMS AVX2 vs scalar energy `E` parity (`3-R99`) | `owner-decision` | `0a9b6c8` | `simd_vs_scalar_differential_all_kernels` | Exact 64-bit sum normative; AVX2 widened via `hsum_madd_i64_avx2` |
| A2-02 | Golomb-Rice quotient `q == 4096` accepted (`4.1-R4`, `App2-B3`) | `implemented` | `0a9b6c8` | `golomb_rice_q_4096_boundary` | `read_unary_zeros` allows `q <= 4096`, rejects `q >= 4097` |
| A2-03 | Encoder chunk/SeekTable/WaveMeta/TagMeta caps (`App1-A3`, `App1-A4`) | `open` | `0a9b6c8` | `encoder_and_metadata_caps_enforced` | Cap SeekTable at `11,184,808`; omit & clear flag if exceeded |
| A2-04 | `ExactFile` flag accuracy (`App1-B4`) | `implemented` | `0a9b6c8` | `exact_file_flag_and_tkx1_rejection` | Set only when tail captured or absent and metadata `<= 256 MiB` |
| A2-05 | Range decode (`--seek`) integrity, continuity, fallback stream clear (`App1-A1/A2`, `App2-A3`) | `implemented` | `0a9b6c8` | `range_decode_integrity_and_fallback_and_write_errors` | CRC/type checks, `f_start <= range_start`, continuity, exact sample count |
| A2-06 | Write errors preserved on `decode_stream` exit (`takx_codec.cpp:2311`) | `implemented` | `0a9b6c8` | `range_decode_integrity_and_fallback_and_write_errors` | Never clear write failbit; check flush on both sequential & seek |
| A2-07 | Unified MD5 verification rules (`App2-A1/A2/B8`, `App3-B8`) | `open` | `0a9b6c8` | `md5_rules_and_crc_before_header_checks` | Full `.takx` decode verifies MD5; sidecar always verifies; footer zeros when `!write_md5` |
| A2-08 | Remove unimplemented `"TKX1"` acceptance (`App1-D1`, `App2-D3`) | `implemented` | `0a9b6c8` | `exact_file_flag_and_tkx1_rejection` | Accept `"TKX2"` only across codec & transcoder |
| A2-09 | Per-kernel SIMD vs scalar differential unit tests + `TAKX_DISABLE_SIMD` | `open` | `0a9b6c8` | `simd_vs_scalar_differential_all_kernels`, `test_conformance.py` (`TAKX_DISABLE_SIMD=1`) | Edge FIR, dense LPC, Huber, legacy NLMS, TAK `reconstruct_subframe` |

### §3. Build Warnings, Gating & CI Hardening

| ID | Requirement / Defect | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| A3-01 | Fix GCC `-Warray-bounds` (`seek_index.hpp`) + `TAKX_WERROR` option | `implemented` | `53d708d`, `4b13ec7` | Local `-DTAKX_WERROR=ON` (0 warnings / 45 TUs) | `-Werror` / `/WX` enabled in CI workflows |
| A3-02 | Top-level `permissions: contents: read`, `concurrency`, `timeout-minutes` | `open` | `4b13ec7` | YAML validation (`ci.yml`, `matrix_compat.yml`, `release.yml`, `codeql.yml`) | Cancels superseded PRs; never cancels `main` |
| A3-03 | `release.yml` pre-flight check, least-privilege publish, attestations, `workflow_dispatch` | `implemented` | `4b13ec7` | YAML validation (`release.yml`) | Checks CI/Compat/CodeQL on SHA; `actions/attest-build-provenance` v4.2.2; LGPL §6 note |
| A3-04 | Pin Chocolatey `ffmpeg` version (`ci.yml`) & `subprocess` timeout (`test_sanitizers.py`) | `implemented` | `4b13ec7` | `ci.yml`, `test_sanitizers.py` | Pinned `ffmpeg --version=9.0.2`; `timeout_sec=15` in `run_san` |
| A3-05 | Shard `test_encoder_matrix.py` across 3 jobs in `matrix_compat.yml` | `implemented` | `4b13ec7` | `test_encoder_matrix.py --shard I/N`, `matrix_compat.yml` | Keeps all 810 checks across 3 parallel shards (`0/3`, `1/3`, `2/3`) |
| A3-06 | Expand `.clang-tidy` (`src/io` + narrowing/widening checks) | `implemented` | `4b13ec7`, `fix/2.2.1` | 49/49 TUs clean under `clang-tidy --warnings-as-errors='*'` with widening checks ON | Same as `D22` |
| A3-07 | Windows/macOS `find_package` + `FetchContent` + `TAKX_REQUIRE_PYTHON` + README build cmds | `implemented` | `4b13ec7` | Local full + `--component takx_mit` `find_package`, `FetchContent`, single-cmd `clang++`, `-DTAKX_REQUIRE_PYTHON=ON` | All consumer & README build flows verified locally on Windows; CI matrix ready |
| A3-08 | Branch protection & repo settings `gh api` commands committed | `closed-spec` | `fix/2.2.1` | `docs/REPOSITORY_SETTINGS.md` | Exact `gh api` commands committed; branch protection deferred while GitHub Actions is disabled |

---

## Appendix 1 — TAK-X Format Specification §§1–3

| ID | Requirement Area | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| App1-A1 | Range decode integrity checks (`codec:1860-1929`) | `implemented` | `0a9b6c8` | `range_decode_integrity_and_fallback_and_write_errors` | Reconciled with `App1-A2`: trailing corrupt SeekTable falls back cleanly while unknown/corrupt in-range chunks throw |
| App1-A2 | Seek fallback `clear()` & subtraction offset check (`codec:1579,1731,1759`) | `implemented` | `0a9b6c8` | `range_decode_integrity_and_fallback_and_write_errors` | `takx_in.clear()` & `corr_in->clear()` before linear fallback |
| App1-A3 | Encoder payload/metadata/tag caps (`codec:386,419,467`) | `open` | `0a9b6c8` | `encoder_and_metadata_caps_enforced` | Validated before emitting any byte |
| App1-A4 | Policy for streams > 11,184,808 frames | `open` | `0a9b6c8` | `encoder_and_metadata_caps_enforced` | Omit SeekTable & clear `HasSeekTable` in header |
| App1-B1 | `WaveMeta` subtraction check (`codec:2127,1958`) | `implemented` | `53d708d` | `wavemeta_64bit_wrap_rejected_main_and_sidecar` | Spec updated in §5; invalid vectors added in §4 |
| App1-B2 | Legacy NLMS AVX2/scalar `E` parity (`takx_nlms.cpp:350-355`) | `owner-decision` | `0a9b6c8` | `simd_vs_scalar_differential_all_kernels` | Normative exact 64-bit sum; legacy vector added in §4 |
| App1-B3 | `takx_predictor.cpp:803` subtraction length checks | `open` | `53d708d` | `length_wrap_32bit_rejected` | All `decode_int_frame` reads via `ByteReader` |
| App1-B4 | `ExactFile` flag only when tail captured (`codec:1155-1156`) | `implemented` | `0a9b6c8` | `exact_file_flag_and_tkx1_rejection` | Fails `--strict-archival` when tail uncaptured |
| App1-B5 | Write zero MD5 in footer when `write_md5 == false` (`codec:1448`) | `implemented` | `0a9b6c8` | `md5_rules_and_crc_before_header_checks` | Footer bytes `25..40` stay zero; sidecar still carries digests |
| App1-B6 | Per-type chunk caps in `inspect_stream` & range decode (`codec:1556,1869`) | `implemented` | `0a9b6c8` | `range_decode_integrity_and_fallback_and_write_errors` | 256 MiB for `WaveMeta`, 64 MiB for all other types |
| App1-B7 | `expand_parcor_levinson` signed overflow (`takx_lpc.cpp:282-296`) | `implemented` | `53d708d`, `fix/2.2.1` | `levinson_and_dense_lpc_signed_overflow_safe`, `known_answer_predictor_arithmetic_from_spec` (`q30`/`q31`) | Delegated D4 Option (b): `Int128` + reject `\|a[j]\| > 2^48`; KAT verifies `(2^44, 2^48]` accepted |
| App1-B8 | Scalar dense LPC signed overflow (`takx_subframe.cpp:675`, `takx_lpc.cpp:547,846`) | `implemented` | `53d708d` | `levinson_and_dense_lpc_signed_overflow_safe` | Exact `Int128` accumulation; spec updated in §5 |
| App1-D1 | Remove `"TKX1"` from `is_takx_magic` / transcoder / header | `implemented` | `0a9b6c8` | `exact_file_flag_and_tkx1_rejection` | `"TKX2"` only |
| App1-D2 | Legacy `run_nlms` encode direction retained solely as test helper | `open` | `0a9b6c8` | `simd_vs_scalar_differential_all_kernels` | Used by differential & invertibility tests |
| App1-E1 | Fix vacuous header tests in `test_headers_and_seek.cpp` (recompute CRC) | `implemented` | `160e413` | `takx_malformed_header_and_chunk_rejection` | Recomputes CRC, asserts exact substrings, adds bps/lossyQ/bit6 |
| App1-E2 | Container rejection unit tests with valid CRCs | `implemented` | `160e413` | `container_rejection_with_valid_crcs` | Unknown chunks, caps, n_samples, footer, SeekTable, TagMeta |
| App1-E3 | Frame-level rejection unit tests (`decode_int_frame` rules) | `implemented` | `160e413` | `int_frame_level_rejection_rules` | Covers every rule in spec lines 191–311 with exact message checks |
| App1-E4 | Known-answer arithmetic unit tests (PARCOR, Levinson, FIR, NLMS, Huber) | `implemented` | `160e413` | `known_answer_predictor_arithmetic_from_spec` | Expected outputs generated independently by `tests/reference_decoder.py` |
| App1-E5 | Direct scalar vs AVX2 differential unit tests | `open` | `0a9b6c8` | `simd_vs_scalar_differential_all_kernels` | Edge FIR, dense LPC, Huber, legacy NLMS, TAK subframe |
| App1-E6 | Valid conformance vectors for all missing §§1–3 features | `open` | `160e413` | `test_conformance.py` (414/414), `reference_decoder.py` (128/128) | 25 valid vectors covering every feature + automated feature verification |
| App1-E7 | Fix `test_predictors.cpp:159-166` (modes 1–3 with parent on mode 3) | `implemented` | `0a9b6c8` | `nlms_legacy_and_v21_huber_nlms_exact_invertibility` | Iterates modes 1..3 with parent on mode 3 |
| App1-E8 | `test_conformance.py` exact expected error text check | `open` | `160e413` | `test_conformance.py` (414/414) | Asserts `returncode == 1` and `expected_error` in stderr |
| App1-F1 | Spec line 144: SeekTable cap `count <= 11,184,808` | `open` | `85f8dcb` | `docs/TAKX_FORMAT.md` §2.3, `tests/reference_decoder.py` | Cap `11,184,808`; encoder omits table & clears `HasSeekTable` |
| App1-F2 | Spec line 116: overflow-free `WaveMeta` check | `closed-spec` | `85f8dcb` | `docs/TAKX_FORMAT.md` §2.3, `tests/reference_decoder.py` | `head_len <= PayloadLength - 16`, `tail_len == PayloadLength - 16 - head_len` |
| App1-F3 | Spec §1.1 & line 386: `/` truncates toward zero | `closed-spec` | `85f8dcb` | `docs/TAKX_FORMAT.md` §§1.1, 3.5 | Defined in §1.1 and cited in legacy NLMS |
| App1-F4 | Spec lines 343–362, 459: Levinson & LPC overflow rules | `closed-spec` | `85f8dcb`, `fix/2.2.1` | `docs/TAKX_FORMAT.md` §§3.4, 3.5, `R8.60`, `known_answer_predictor_arithmetic_from_spec` | Delegated D4 Option (b): exact 128-bit/arbitrary precision; reject Levinson `\|a[k]\| > 2^48` & LPC `\|v\| > 2^42` |
| App1-F5 | Spec line 383: normative 64-bit `E` in legacy NLMS | `closed-spec` | `85f8dcb`, `fix/2.2.1` | `docs/TAKX_FORMAT.md` §3.5, `simd_vs_scalar_differential_all_kernels` | Delegated D3 Option (a): exact 64-bit unsigned sum normative; `2.0.0` AVX2 compatibility break documented |
| App1-F6 | Spec line 62: chunk order, multiplicity & `WaveMeta` placement | `open` | `85f8dcb` | `docs/TAKX_FORMAT.md` §2 | Canonical order, repeat semantics, `WaveMeta` before first frame |
| App1-F7 | Spec lines 63, 137: trailing bytes after footer / `FrameBody` | `closed-spec` | `85f8dcb` | `docs/TAKX_FORMAT.md` §§2, 2.3 | Ignored on sequential decode; not emitted by encoders |
| App1-F8 | Spec lines 78–79: `LossyQuality` & reserved header bytes | `closed-spec` | `85f8dcb` | `docs/TAKX_FORMAT.md` §2.1 | `LossyQuality` validated only when `Lossy` set; reserved ignored |
| App1-F9 | Spec lines 89, 111–112: `ExactFile` reconstruction rule | `open` | `85f8dcb` | `docs/TAKX_FORMAT.md` §2.3 | `head \|\|PCM \|\|tail` vs synthesized WAV/RF64; `.takxc` precedence |
| App1-F10 | Spec lines 175–178: range decode without usable SeekTable | `open` | `85f8dcb` | `docs/TAKX_FORMAT.md` §2.5 | Linear-scan fallback, scan CRC/type checks, non-seekable path |
| App1-F11 | Spec lines 204, 216: Mode 6 edges' `parent`/`child` & planes | `closed-spec` | `85f8dcb` | `docs/TAKX_FORMAT.md` §3.1 | Validated on parse, ignored on lifting steps; explicit plane mapping |
| App1-F12 | Spec line 249: `all_zero` other `ch_hdr` bits | `closed-spec` | `85f8dcb` | `docs/TAKX_FORMAT.md` §3.3 | Bits `1..7` ignored when `all_zero == 1` |
| App1-F13 | Spec lines 224, 288–300: ignored bits (`is_direct`, `n_taps==0`, `nbytes` padding) | `closed-spec` | `85f8dcb` | `docs/TAKX_FORMAT.md` §§3.1, 3.3 | Documented explicitly |
| App1-F14 | Spec line 406: `mu_q10`, `T`, `is_cross` definitions | `closed-spec` | `85f8dcb` | `docs/TAKX_FORMAT.md` §3.5 | Explicit lookup definitions added |
| App1-F15 | Spec line 454: progressive fallback wording | `closed-spec` | `85f8dcb` | `docs/TAKX_FORMAT.md` §3.5 | Covers direct LPC and any subframe with `pos > 0` |
| App1-F16 | Spec lines 100, 235: `0x11` rejected in `.takx`; safety limit placement | `closed-spec` | `85f8dcb` | `docs/TAKX_FORMAT.md` §§2.2, 3.1 | `0x11` explicitly rejected in `.takx`; safety limit covers both tap cases |
| App1-F17 | Spec line 7: qualify/verify verbatim match claim | `open` | `85f8dcb` | `docs/TAKX_FORMAT.md` intro | Verified via conformance suite & independent reference decoder |

---

## Appendix 2 — TAK-X Format Specification §§4–8

| ID | Requirement Area | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| App2-A1 | Verify PCM MD5 on every full `takc -d` by default | `implemented` | `0a9b6c8` | `md5_rules_and_crc_before_header_checks` | `opts.verify_md5 = seek_spec.empty()` in `takc_takx.cpp` |
| App2-A2 | Always verify sidecar digests when `.takxc` attached | `implemented` | `0a9b6c8` | `md5_rules_and_crc_before_header_checks` | Verified regardless of main `HasMd5` flag |
| App2-A3 | Seek branch frame alignment, continuity & exact sample count | `implemented` | `0a9b6c8` | `range_decode_integrity_and_fallback_and_write_errors` | Same as `App1-A1` |
| App2-B1 | `WaveMeta` subtraction check (main + sidecar) | `implemented` | `53d708d` | `wavemeta_64bit_wrap_rejected_main_and_sidecar` | Same as `App1-B1` |
| App2-B2 | Sidecar `--seek` chunk skip cap & CRC verification | `implemented` | `53d708d` | `sidecar_seek_skip_oversized_length_no_hang` | Rejects unknown/oversized chunks & verifies CRC |
| App2-B3 | Rice quotient limit `q == 4096` accepted | `implemented` | `0a9b6c8` | `golomb_rice_q_4096_boundary` | Accepts `4096`, rejects `4097` |
| App2-B4 | Replace all `std::abs(v) > kSampleSafetyLimit` checks | `implemented` | `53d708d` | `int64_min_residual_rejected_int_and_float32` | Uses `takx::exceeds_safety_limit()` everywhere |
| App2-B5 | 32-bit length wrap checks (`takx_float`, `takx_predictor`, `takx_codec`) | `open` | `53d708d` | `length_wrap_32bit_rejected` | Uses `takx::ByteReader` everywhere |
| App2-B6 | Audio frame CRC verification order vs pseudocode | `implemented` | `0a9b6c8` | `md5_rules_and_crc_before_header_checks` | CRC verified before header checks on audio & sidecar frames |
| App2-B7 | `inspect_stream` 64 MiB cap for `TagMeta` | `implemented` | `0a9b6c8` | `range_decode_integrity_and_fallback_and_write_errors` | Same as `App1-B6` |
| App2-B8 | Footer MD5 zeros when `write_md5 == false` | `implemented` | `0a9b6c8` | `md5_rules_and_crc_before_header_checks` | Same as `App1-B5` |
| App2-D1 | Mode 4 conformance vectors (synthetic labeled clearly) | `open` | `160e413` | `synthetic_v2_mode4_mod012_row3_15` (`synthetic: true`) | Covers `mod_mode` 0/1/2 and row `(3,15)` |
| App2-D2 | `decode_residuals_i32` documented as test-only or removed | `implemented` | `0a9b6c8` | `rans_roundtrip_all_modes_and_edge_lengths` | Removed silently truncating `decode_residuals_i32` |
| App2-D3 | Remove `"TKX1"` acceptance | `implemented` | `0a9b6c8` | `exact_file_flag_and_tkx1_rejection` | Same as `App1-D1` |
| App2-E1 | Invalid vectors for all 96 §8 rules + bundled sub-conditions | `implemented` | `160e413`, `fix/2.2.1` | `test_conformance.py`, `reference_decoder.py` (111 invalid vectors) | Full `R8.1`–`R8.96` + Rice `k=32`, Mode 4/5 `mod_mode=2` no parent, `.takxc` `0x10`/CRC/oversize/footer CRC; keyword-validated full needles |
| App2-E2 | Invalid float vectors (Float32/Float64 mode, `exp_shift`, `mant_tz`, truncation) | `implemented` | `160e413`, `fix/2.2.1` | `r8_77`..`r8_81` (13 float invalid vectors) | Full Float32 + Float64 coverage incl. `exp_shift` `±65`/`±81`, `mant_tz` `25`/`54`, int/tail/hi truncation |
| App2-E3 | Non-zero hybrid correction vector + Float32/64 hybrid + hybrid seek | `implemented` | `160e413` | `hybrid_lossy3`, `hybrid_float32_lossy2`, `hybrid_float64_lossy2`, `hybrid_multiframe_seek` | Asserts `lossy_sha256 != lossless_sha256` on all 4 |
| App2-E4 | Valid vectors covering all missing §§4–6 features + manifest tags | `implemented` | `160e413` | `test_conformance.py` (`detect_stream_features`) | Fails if any declared feature disappears on regeneration |
| App2-E5 | Fix vacuous header tests (`test_headers_and_seek.cpp`) | `implemented` | `160e413` | `takx_malformed_header_and_chunk_rejection` | Same as `App1-E1` |
| App2-E6 | Expanded `test_rans.cpp` unit tests | `implemented` | `160e413`, `fix/2.2.1` | `rans_exhaustive_edge_and_rejection_cases` | Added Mode 3 underrun, Mode 4 scale > 115, exact `CHECK_THROWS_CONTAINS` on all truncations |
| App2-E7 | Expanded `test_sanitizers.py` (`.takxc`, `.takc`, Float32/64, structured lengths) + libFuzzer | `implemented` | `160e413`, `fix/2.2.1` | `sanitizer_fuzz_suite` (35/35, 336 fuzz streams), 4 `fuzz_corpus_replay_*` suites, 29 committed seeds | Added `.takc` mutations, multi-chunk structured lengths, QOA PCM check, CRC-repairing mutators, `fuzzer-no-link` on libs |
| App2-E8 | Sidecar rejection unit tests with repaired CRCs | `implemented` | `160e413` | `sidecar_rejection_with_repaired_crcs` | All header/footer/alignment/swapped/unknown-chunk checks |
| App2-F1 | Normative rANS tables (`docs/takx_rans_tables.json` + SHA-256 + check) | `closed-spec` | `85f8dcb` | `tools/check_docs.py` (`check_rans_tables`), `docs/takx_rans_tables.json` | 7,680 values exported, SHA-256 verified against headers & spec |
| App2-F2 | Mode 4 row `(3,15)` slots 4076..4095 triple definition | `closed-spec` | `85f8dcb` | `docs/TAKX_FORMAT.md` §4.3 | Defined as `(sym=0, freq=1, bias=0)`, unreachable in valid streams |
| App2-F3 | Explicit `[shape][lut_idx]` & consistent scale index naming | `closed-spec` | `85f8dcb` | `docs/TAKX_FORMAT.md` §§4.3, 4.4 | Unified `base_scale` / `scale` / `lut_idx` naming |
| App2-F4 | Specify `.takxc` container layout (`WaveMeta`/`SeekTable`/order/caps) | `open` | `85f8dcb` | `docs/TAKX_FORMAT.md` §6.1, `takx_codec.cpp` | Unknown `.takxc` chunks rejected on both sequential & `--seek` |
| App2-F5 | Consistent MD5 rules across spec §§6.3, 7, 8 | `closed-spec` | `85f8dcb` | `docs/TAKX_FORMAT.md` §§1.4, 2.4, 6.4, 7, 8 | Matches §2 implementation across all sections |
| App2-F6 | Overflow-free `WaveMeta` rule in spec line 116 | `closed-spec` | `85f8dcb` | `docs/TAKX_FORMAT.md` §2.3 | Same as `App1-F2` |
| App2-F7 | Float conventions (RNE, modular casts, trailing bytes) | `closed-spec` | `85f8dcb` | `docs/TAKX_FORMAT.md` §5 | IEEE-754 RNE, modular `u32`/`u64`, trailing bytes ignored |
| App2-F8 | Numbered complete §8 rejection checklist + check precedence | `closed-spec` | `85f8dcb`, `fix/2.2.1` | `docs/TAKX_FORMAT.md` §§8.0–8.7 (`R8.1`–`R8.96`) | 96 numbered rejection rules + §8.0 normative check precedence |
| App2-F9 | Seek branch in spec §7 / §2.5 | `open` | `85f8dcb` | `docs/TAKX_FORMAT.md` §§2.5, 7 | Complete seek & fallback rules |
| App2-F10 | Decoder memory bound & trailing data after footer | `open` | `85f8dcb` | `docs/TAKX_FORMAT.md` §§2, 7 | Documented in-flight memory bound & trailing byte behavior |
| PartB-Ref | Independent Python reference decoder (`tests/reference_decoder.py`) | `implemented` | `85f8dcb`, `fix/2.2.1` | `reference_decoder_conformance` (incl. `v2.1.1`), `test_takx.py` (11 round-trip cross-checks) | Zero shared code with `src/`; verifies full, hybrid, seek, `v2.1.1`, and multi-format fresh encodes |

---

## Appendix 3 — Product Claims, CLI, I/O, TAK 2.3.3 Compat & Licensing

| ID | Requirement Area | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| App3-A1 | Install license files (`LICENSE`, `LICENSE-LGPL-2.1`, `NOTICE`) + MIT component split | `implemented` | `bc90b58` | `CMakeLists.txt` (`takx_mit` / `takx_compat`), `ci.yml` | Installs licenses into `share/licenses/takx`; verified zero LGPL files in `takx_mit` |
| App3-A2 | Document CLI exit codes (`0` / `1`) in README + `--help` + tests | `implemented` | `4caec89`, `fix/2.2.1` | `README.md`, `takc.cpp` (`--help`), `takdecomp_matrix.sh`, `test_tak_compat_extended.py` | Documents `0` success / `1` error in README and `--help` |
| App3-A3 | `docs/TAK_FORMAT.md`: "Extensions written by this implementation" | `open` | `4caec89` | `docs/TAK_FORMAT.md` | Documents `TKST`, 43-byte `TAKC`, `-lossy`, encoder limits (1–6 ch, 6–192 kHz), `Takc.exe` behavior |
| App3-A4 | Print APEv2 tags in `do_file_info` for `.tak` | `implemented` | `4caec89` | `test_multiformat.py` (`-fi base16.tak` asserts `Test Artist`) | `do_file_info` prints extracted APEv2 tags |
| App3-A5 | README: "IMA-ADPCM read/write, MS-ADPCM read, WAV only" | `closed-spec` | `4caec89` | `README.md` | Format matrix updated to match `audio_transcoder.cpp` |
| App3-B1 | Reject `ch > 32` before IMA-ADPCM decode (`pcm_containers.cpp:356`) | `implemented` | `53d708d` | `io_containers_memory_safety_and_hangs` | Checked at `fmt ` parse |
| App3-B2 | Reject RF64 `ds64` data size exceeding file size (`pcm_containers.cpp:307-310`) | `implemented` | `53d708d` | `io_containers_memory_safety_and_hangs` | Rejects when `ds64_data_sz > remaining` |
| App3-B3 | Validate WAV/Wave64/CAF `channels`, `bps`, `block_align`, tags | `implemented` | `53d708d` | `io_containers_memory_safety_and_hangs` | Enforced across WAV, Wave64, CAF |
| App3-B4 | Reject `ch == 0` on G.711 WAV (`pcm_containers.cpp:343-346`) | `implemented` | `53d708d` | `io_containers_memory_safety_and_hangs` | Checked at `fmt ` parse |
| App3-B5 | Cap `reserve()` in `native_flac.cpp:400` and `native_qoa.cpp:73` | `implemented` | `53d708d` | `io_containers_memory_safety_and_hangs` | Capped by `min(size * 16, 64 MiB)` |
| App3-B6 | Fix GCC `-Warray-bounds` (`seek_index.hpp`) & enforce `-Werror`/`/WX` | `implemented` | `53d708d`, `4b13ec7` | `length_wrap_32bit_rejected`, `-DTAKX_WERROR=ON` | `seek_index.hpp` fixed; `TAKX_WERROR` enabled in CI |
| App3-B7 | Split `simd_dot.hpp` (MIT -> `include/takx/simd_primitives.hpp`, TAK -> LGPL) | `implemented` | `bc90b58`, `fix/2.2.1` | `tools/check_docs.py` (`check_mit_library_purity`), `NOTICE` §3 side-by-side table | `simd_dot.hpp` vs FFmpeg `takdec.c`/`takdsp.c` comparison & delegated decision recorded in `NOTICE` & `docs/VERIFICATION.md` |
| App3-B8 | Align `.tak` `-t` vs `-md5` documentation (`README.md`, `--help`) | `implemented` | `4caec89`, `4d1a96f`, `fix/2.2.1` | `README.md`, `takc.cpp` (`--help`), `test_tak_compat_extended.py`, `takdecomp_matrix.sh` | Clarifies `.tak -t` checks CRCs and `-md5` adds PCM digest; `.takx` verifies both |
| App3-B9 | Non-zero exit on declined / non-interactive overwrite prompt (`takc.cpp:579`) | `implemented` | `4caec89` | `takdecomp_matrix.sh`, `test_tak_compat_extended.py` | Exits `1` and preserves destination on declined or non-interactive stdin |
| App3-B10 | Reject non-TAK output extension in encode mode unless `-tak`/`-x` explicit | `implemented` | `4caec89` | `takdecomp_matrix.sh`, `test_tak_compat_extended.py` | Exits `1` with message naming the two-step conversion route |
| App3-B11 | Fix `takc --seek=... in.tak out.takx` (`check_md5 = seek_spec.empty()`) | `implemented` | `4caec89` | `test_tak_compat_extended.py` (`--seek=1000:5000`) | Skips full-stream MD5 on partial range cross-transcode |
| App3-B12 | Atomic temp-file / cleanup guard on every output path | `open` | `4caec89` | `test_tak_compat_extended.py` (81/81 incl. D10 failed TAK `-overwrite`), `tak_encoder.cpp`, `takc_compat_encode.cpp`, `takx_encode.cpp`, `takx_decode.cpp`, `audio_transcoder.cpp`, `ffmpeg_bridge.cpp` | Unique sibling temp files + flush + `std::filesystem::rename` without pre-deleting destination |
| App3-B13 | Unify `-tn` max across code, `--help`, and README | `implemented` | `4caec89` | `test_tak_compat_extended.py`, `takc.cpp`, `README.md` | Unified to `0/Auto/Max` or `1..64` everywhere |
| App3-B14 | `write_raw_stream` int/float conversion or clean rejection + `.ulaw`/`.alaw` rule | `implemented` | `4caec89` | `test_tak_compat_extended.py` (`--raw=44100:2:f32le`, `.ulaw` guard) | `write_raw_stream` converts between int & float; raw `.ulaw`/`.alaw` input requires `--raw` |
| App3-B15 | Align `.takx` -> `.tak` pre-check (`1..6 ch`, `6000..192000 Hz`) | `implemented` | `4caec89` | `test_tak_compat_extended.py` (8-ch `.takx` -> `.tak`) | Reports actual TAK 2.3.3 encoder limits before decoding |
| App3-B16 | Unify `--max-decode-taps` range across help, parser, error | `implemented` | `4caec89` | `test_tak_compat_extended.py`, `takc.cpp` | Unified to `0` (preset default) or `4..256` |
| App3-B17 | Fix `docs/EXPERIMENTS.md` arithmetic/coverage/historical function names | `open` | `103d747` | `tools/check_docs.py` (recomputes E001, E008, E010) | E001 `25.8%`, E002 `34.7%`, E004 `44.1-192 kHz`, E008 `575 581`/`+7.5%`, E009/E010 fixed |
| App3-B18 | Fix `docs/TAK_FORMAT.md:44` ("50 coding modes + mode 0") | `closed-spec` | `4caec89` | `docs/TAK_FORMAT.md` | Updated wording and removed evaluative phrasing |
| App3-B19 | Fix `NOTICE` & `README` SPDX wording + copyright lines + QOA MIT copyright | `implemented` | `bc90b58`, `4caec89`, `fix/2.2.1` | `tools/check_docs.py` (`check_spdx`), `NOTICE`, `native_qoa.cpp`, `.github/workflows/fuzz.yml` | Added QOA upstream MIT copyright (`Dominic Szablewski`), fixed `takx_psycho.cpp` first commit (`3a662e8`), fixed `NOTICE:86/93`, added SPDX to `fuzz.yml` |
| App3-B20 | Clarify README `--extended` verification & threading notes | `closed-spec` | `4caec89` | `README.md` | States auto-threading for encode speeds and real codec probing for Table 3 |
| App3-C1 | `benchmark.py` TAK 2.3.3 column from real attempt instead of stub | `implemented` | `103d747` | Local `tools/benchmark.py --extended --json` (7/7 verified bit-exact) | Invokes `takc -e -tak` + decode verification; reports `Unsupported` only on refusal/mismatch |
| App3-C2 | `benchmark.py` FLAC/WavPack real attempt + lossless verification + JSON output | `open` | `103d747` | Local `tools/benchmark.py --extended` & seeded `anoisesrc=seed=42` synthetic benchmark, `docs/assets/benchmark_*.json`, `tools/check_docs.py` | Real probing caught bit-exact FFmpeg FLAC/WavPack DAW-stem round-trips; updated Table 2 & Table 3 JSON/README |
| App3-D1 | Wire or remove unreferenced `FrameEncoder` | `implemented` | `4caec89` | `tak233_frame_encoder_roundtrip_and_validation`, `test_tak_compat_extended.py` (D5 8-bit 96 kHz `-p4 -lossy2 -c`), `tak_encoder.cpp` | Wired `FrameEncoder` into `encode_stream_impl` with unconditional `corr_cfg.frame_size_limit = frame_samples` |
| App3-D2 | Remove stale `verify_lossy_encoded` declaration (`takc_cli.hpp:204`) | `implemented` | `4caec89` | `src/cli/takc_cli.hpp` | Removed stale declaration |
| App3-E1 | Expand `test_sanitizers.py` seeds & structured mutants + libFuzzer targets | `implemented` | `160e413`, `fix/2.2.1` | Same as `App2-E7` & `D8` | Same as `App2-E7` & `D8` |
| App3-E2 | TAK 2.3.3 `--seek` tests (`-st`, sync-search, hybrid `.tak`+`.takc`) | `open` | `103d747` | `tests/test_tak_compat_extended.py` (`tak_compat_extended` CTest) | Tests inside-first, cross-frame, end-of-stream, `-st`, sync-search, and hybrid seek |
| App3-E3 | Reference `Takc.exe` check on `-st` & `-lossy3` main stream | `implemented` | `103d747` | `tests/takdecomp_matrix.sh`, verified locally against Reference `Takc.exe` 2.3.3 | Verified `Takc.exe -t` & `-d` accept `-st` (`TKST`), `-lossy3`, and `-p5` with bit-identical PCM |
| App3-E4 | TAK 2.3.3 thread determinism tests (`-tn1`, `-tn4`, `-tn8`) | `implemented` | `103d747` | `tests/test_tak_compat_extended.py` | Byte-identical `.tak` encode across `-tn1/-tn4/-tn8` and `.wav` decode `-tn1/-tn8` |
| App3-E5 | Non-zero hybrid conformance vector assertion | `implemented` | `160e413` | `test_conformance.py`, `generate_vectors.py` | Same as `App2-E3` |
| App3-E6 | Presets `-p0e`..`-p4m`, `-pMax`, `-p5` round-trip tests | `open` | `103d747` | `tests/test_tak_compat_extended.py` | All 17 presets round-tripped in TAK 2.3.3 & TAK-X + Reference `Takc.exe` check |
| App3-E7 | Missing CLI option tests (`--in-format`, `-fsl#`, `-wm46`, `-c`, `-noc`, tags, 8/32-bit) | `implemented` | `103d747`, `fix/2.2.1` | `tests/test_tak_compat_extended.py` | Full option + `-wm46` actual metadata cap assertion + 8/32-bit native containers |
| App3-E8 | `test_multiformat.py:389` explicit SKIP/fail when FFmpeg encoder missing | `implemented` | `103d747` | `tests/test_multiformat.py` | Prints `[SKIP]` and tracks `SKIP=` count in summary |
| App3-E9 | `TAKX_DISABLE_SIMD` scalar x86 verification mode | `open` | `0a9b6c8` | `simd_vs_scalar_differential_all_kernels`, `test_conformance.py` (`TAKX_DISABLE_SIMD=1`) | Runtime env & API switch in SIMD dispatch |
| App3-E10 | `UBSAN_OPTIONS=halt_on_error=1` on unit tests in sanitizer job | `implemented` | `4b13ec7` | `.github/workflows/ci.yml` (`sanitizers`) | Set `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1` |
| App3-E11 | QOA full-scale square wave encode test & `int64_t` overflow fix | `implemented` | `53d708d` | `io_containers_memory_safety_and_hangs` | `native_qoa.cpp:173` promoted to `int64_t` |
| App3-F1 | Public header docs (`takx_codec.hpp`, `audio_transcoder.hpp`: throws, cleanup, threads, ABI) | `closed-spec` | `4caec89` | `include/takx/takx_codec.hpp`, `include/tak_io/audio_transcoder.hpp` | Documented exceptions, atomic cleanup, thread safety, static-lib ABI policy |
| App3-F2 | Complete README CLI table (incl. TAK-X no-ops) | `closed-spec` | `4caec89` | `README.md` | Every accepted option documented, including TAK-X no-op flags |
| App3-F3 | README format matrix notes (to/from TAK/TAK-X, in-memory, TAK limits) | `closed-spec` | `4caec89` | `README.md` | Explicit scope, memory behavior, and TAK 2.3.3 limits |
| App3-F4 | `SECURITY.md` non-absolute wording | `open` | `53d708d` | `SECURITY.md` | Same as `A1-11` |
| App3-F5 | `EXPERIMENTS.md:581` define "bit-identical" as decoded PCM | `closed-spec` | `103d747` | `docs/EXPERIMENTS.md` | Same as `App3-B17` |
| App3-Misc-1 | Fixture provenance script (`tests/regenerate_ref_fixtures.py`) & `NOTICE` evidence table | `implemented` | `bc90b58`, `fix/2.2.1` | `tests/regenerate_ref_fixtures.py`, `tests/fixtures/README.md`, `NOTICE`, `test_tak_compat_extended.py` | Pinned `Takc.exe` SHA-256; all 11 ref `.tak` regenerated from MIT WAVs preserving `D17` odd/partial-frame edge cases |
| App3-Misc-2 | Deterministic stream-hash manifest & `llvm-cov` coverage reporting + README drift check | `open` | `103d747` | `tests/test_stream_hashes.py` (74/74), local Clang 23 `llvm-cov` (12/12 CTest: 89.21% lines / 94.76% funcs / 86.96% regions / 76.96% branches; `takx_core` 96.05% lines), `docs/assets/coverage_summary.json`, `tools/check_docs.py` | Switched `ci.yml` `coverage` job to `RelWithDebInfo` after local `-O0` run caught 1500s CTest timeout; published figures in `README.md` with drift check |
| App3-Misc-3 | Windows `SearchPathW` & UTF-8 CLI (`wmain` + manifest), README polish (<90w intro + badges + macOS x64), neutral comments, `trace.hpp` path | `open` | `4caec89` | `test_tak_compat_extended.py` (79/79 incl. UTF-8 filename), `tools/check_docs.py` (`check_promotional_phrases`), `ffmpeg_bridge.cpp` | All §10 & §11 polish items complete |
| App3-Misc-4 | Pure-move split of `takx_rans.hpp`, `tak_encoder.cpp`, `takx_codec.cpp` | `implemented` | `10dd280` | `stream_hash_manifest` (74/74), `cpp_unit_tests` (40/40), `test_conformance.py` (414/414), `test_decoder_matrix.py` (270/270), `test_roundtrip.py` (810/810), `test_encoder_matrix.py` (810/810), `takdecomp_matrix.sh` (69/69), `test_loud_stereo.py` (48/48) | Split along clean module seams; zero bitstream drift across all 2,007 TAK 2.3.3 reference & round-trip checks |
| A12-Release | Prepare `2.2.0` (`version.hpp`, `CHANGELOG.md` Security & spec notes, `README.md`, `check_docs.py --tag v2.2.0`) | `open` | `348a597` | `tools/check_docs.py --tag v2.2.0` + full local verification suite (ASan+UBSan, 44/44 clang-tidy, 12/12 llvm-cov, 2,007 ref/roundtrip matrix checks, 446/446 conformance incl. pinned `v2.1.1` vectors, LF `.gitattributes`, consumers, benchmarks) | Merged to `main` per owner directive with GitHub Actions disabled |
