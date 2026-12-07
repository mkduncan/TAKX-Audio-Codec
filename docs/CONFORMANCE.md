# TAKX Audio Codec — 2.2.0 Conformance & Hardening Ledger

This ledger tracks every work item across the 2.2.0 security, conformance, and hardening programme (Part A §§1–12 and Appendices 1–3). It is updated in the same commit as every code, test, or specification change.

## Status Legend

- **Closed (code)**: Resolved by changing code and guarded by a regression test or conformance vector.
- **Closed (spec)**: Resolved by correcting or completing `docs/TAKX_FORMAT.md` / product documentation.
- **Closed (code+spec)**: Resolved in both code and specification, guarded by tests/vectors.
- **Closed (verified)**: Verified via test/CI infrastructure or packaging check.
- **Pending heavy/CI**: Implementation and light local unit tests complete; awaiting deferred ASan/UBSan/full-matrix/CI verification.
- **Open**: Not yet started.

## Summary Totals

| Section / Appendix | Total Items | Closed (code / code+spec / verified) | Closed (spec) | Pending CI re-enable | Open |
|---|---:|---:|---:|---:|---:|
| Part A §1 (Memory Safety & Hangs) | 11 | 11 | 0 | 0 | 0 |
| Part A §2 (Decode Correctness & SIMD Parity) | 9 | 9 | 0 | 0 | 0 |
| Part A §3 (Build Warnings, Gating & CI) | 8 | 7 | 0 | 1 | 0 |
| Appendix 1 (Spec §§1–3: Container & Integer Frames) | 39 | 22 | 17 | 0 | 0 |
| Appendix 2 (Spec §§4–8 & Part B Ref Decoder) | 33 | 23 | 10 | 0 | 0 |
| Appendix 3 (Product Claims, CLI, I/O, Compat, Licensing & Release) | 50 | 40 | 10 | 0 | 0 |
| **Total** | **150** | **112** | **37** | **1** | **0** |

---

## Part A — Code Review, Process, Licensing & Documentation

### §1. Memory Safety & Hangs on Untrusted Input

| ID | Requirement / Defect | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| A1-01 | `WaveMeta` 64-bit wrap heap over-read (`takx_codec.cpp:2127`, `:1958`) | Closed (code) | `53d708d` | `wavemeta_64bit_wrap_rejected_main_and_sidecar` | Subtraction check via `ByteReader` |
| A1-02 | IMA-ADPCM stack overflow (`pcm_containers.cpp:374`, `ch > 32`) | Closed (code) | `53d708d` | `io_containers_memory_safety_and_hangs` | Reject `ch == 0 \|\| ch > 32` at `fmt ` parse |
| A1-03 | RF64 `ds64` heap over-read (`pcm_containers.cpp:307-308`) | Closed (code) | `53d708d` | `io_containers_memory_safety_and_hangs` | Reject `ds64_data_sz > remaining` |
| A1-04 | AIFF `SSND` 32-bit offset wrap (`pcm_containers.cpp:640`) | Closed (code) | `53d708d` | `io_containers_memory_safety_and_hangs` | Check `offset <= body.size() - 8u` via `ByteReader` |
| A1-05 | Unvalidated WAV/Wave64/CAF `block_align`/`bps` & G.711 div-by-zero | Closed (code) | `53d708d` | `io_containers_memory_safety_and_hangs` | Validate layout & reject unknown tags / `ch == 0` |
| A1-06 | Infinite loops: Wave64 `pos + adv` wrap & sidecar `--seek` skip | Closed (code) | `53d708d` | `sidecar_seek_skip_oversized_length_no_hang`, `io_containers_memory_safety_and_hangs` | Subtraction advance; cap & CRC-verify sidecar skip |
| A1-07 | 32-bit length wraps (`takx_predictor`, `takx_float`, `takx_codec`, `seek_index`) | Closed (code) | `53d708d` | `length_wrap_32bit_rejected` | `ByteReader` subtraction checks & `seek_index` division check |
| A1-08 | Unbounded allocations (`native_flac.cpp:400`, `native_qoa.cpp:73`, ADPCM) | Closed (code) | `53d708d` | `io_containers_memory_safety_and_hangs` | Cap initial `reserve()` by input size & 64 MiB |
| A1-09 | Signed overflow (`std::abs(INT64_MIN)`, Levinson, scalar LPC, FLAC FIXED/LPC, QOA enc, MS-ADPCM) | Closed (verified) | `53d708d` | `int64_min_residual_rejected_int_and_float32`, `levinson_and_dense_lpc_signed_overflow_safe`, `io_containers_memory_safety_and_hangs` | `exceeds_safety_limit()` + `takx::Int128` + `\|a[j]\| <= 2^44` + MS-ADPCM `int64_t` / clamped `delta` |
| A1-10 | Unified bounds-checked reader (`include/takx/byte_reader.hpp`) | Closed (code) | `53d708d` | `byte_reader_and_int128_arithmetic` | Adopted across `src/takx` & `src/io` |
| A1-11 | `SECURITY.md` absolutes replaced with enforced checks & tested coverage | Closed (code) | `53d708d` | `SECURITY.md` | Documented accurately |

### §2. Decode Correctness & SIMD Parity

| ID | Requirement / Defect | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| A2-01 | Legacy 64-tap NLMS AVX2 vs scalar energy `E` parity (`3-R99`) | Closed (code) | `0a9b6c8` | `simd_vs_scalar_differential_all_kernels` | Exact 64-bit sum normative; AVX2 widened via `hsum_madd_i64_avx2` |
| A2-02 | Golomb-Rice quotient `q == 4096` accepted (`4.1-R4`, `App2-B3`) | Closed (code) | `0a9b6c8` | `golomb_rice_q_4096_boundary` | `read_unary_zeros` allows `q <= 4096`, rejects `q >= 4097` |
| A2-03 | Encoder chunk/SeekTable/WaveMeta/TagMeta caps (`App1-A3`, `App1-A4`) | Closed (code) | `0a9b6c8` | `encoder_and_metadata_caps_enforced` | Cap SeekTable at `11,184,808`; omit & clear flag if exceeded |
| A2-04 | `ExactFile` flag accuracy (`App1-B4`) | Closed (code) | `0a9b6c8` | `exact_file_flag_and_tkx1_rejection` | Set only when tail captured or absent and metadata `<= 256 MiB` |
| A2-05 | Range decode (`--seek`) integrity, continuity, fallback stream clear (`App1-A1/A2`, `App2-A3`) | Closed (code) | `0a9b6c8` | `range_decode_integrity_and_fallback_and_write_errors` | CRC/type checks, `f_start <= range_start`, continuity, exact sample count |
| A2-06 | Write errors preserved on `decode_stream` exit (`takx_codec.cpp:2311`) | Closed (code) | `0a9b6c8` | `range_decode_integrity_and_fallback_and_write_errors` | Never clear write failbit; check flush on both sequential & seek |
| A2-07 | Unified MD5 verification rules (`App2-A1/A2/B8`, `App3-B8`) | Closed (code) | `0a9b6c8` | `md5_rules_and_crc_before_header_checks` | Full `.takx` decode verifies MD5; sidecar always verifies; footer zeros when `!write_md5` |
| A2-08 | Remove unimplemented `"TKX1"` acceptance (`App1-D1`, `App2-D3`) | Closed (code) | `0a9b6c8` | `exact_file_flag_and_tkx1_rejection` | Accept `"TKX2"` only across codec & transcoder |
| A2-09 | Per-kernel SIMD vs scalar differential unit tests + `TAKX_DISABLE_SIMD` | Closed (code) | `0a9b6c8` | `simd_vs_scalar_differential_all_kernels`, `test_conformance.py` (`TAKX_DISABLE_SIMD=1`) | Edge FIR, dense LPC, Huber, legacy NLMS, TAK `reconstruct_subframe` |

### §3. Build Warnings, Gating & CI Hardening

| ID | Requirement / Defect | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| A3-01 | Fix GCC `-Warray-bounds` (`seek_index.hpp`) + `TAKX_WERROR` option | Closed (code) | `53d708d`, `4b13ec7` | Local `-DTAKX_WERROR=ON` (0 warnings / 45 TUs) | `-Werror` / `/WX` enabled in CI workflows |
| A3-02 | Top-level `permissions: contents: read`, `concurrency`, `timeout-minutes` | Closed (code) | `4b13ec7` | YAML validation (`ci.yml`, `matrix_compat.yml`, `release.yml`, `codeql.yml`) | Cancels superseded PRs; never cancels `main` |
| A3-03 | `release.yml` pre-flight check, least-privilege publish, attestations, `workflow_dispatch` | Closed (code) | `4b13ec7` | YAML validation (`release.yml`) | Checks CI/Compat/CodeQL on SHA; `actions/attest-build-provenance` v4.2.2; LGPL §6 note |
| A3-04 | Pin Chocolatey `ffmpeg` version (`ci.yml`) & `subprocess` timeout (`test_sanitizers.py`) | Closed (code) | `4b13ec7` | `ci.yml`, `test_sanitizers.py` | Pinned `ffmpeg --version=9.0.2`; `timeout_sec=15` in `run_san` |
| A3-05 | Shard `test_encoder_matrix.py` across 3 jobs in `matrix_compat.yml` | Closed (code) | `4b13ec7` | `test_encoder_matrix.py --shard I/N`, `matrix_compat.yml` | Keeps all 810 checks across 3 parallel shards (`0/3`, `1/3`, `2/3`) |
| A3-06 | Expand `.clang-tidy` (`src/io` + narrowing/widening checks) | Closed (verified) | `4b13ec7` | Full 44-TU `clang-tidy -p build --quiet --warnings-as-errors='*'` sweep (44/44 clean) | Fixed 2 `performance-unnecessary-*` diagnostics in `tak_encoder.cpp` & `test_harness.hpp` |
| A3-07 | Windows/macOS `find_package` + `FetchContent` + `TAKX_REQUIRE_PYTHON` + README build cmds | Closed (verified) | `4b13ec7` | Local full + `--component takx_mit` `find_package`, `FetchContent`, single-cmd `clang++`, `-DTAKX_REQUIRE_PYTHON=ON` | All consumer & README build flows verified locally on Windows; CI matrix ready |
| A3-08 | Branch protection & repo settings `gh api` commands prepared | Pending heavy/CI | `4b13ec7` | Delivered in Final Report | Intentionally deferred until owner re-enables GitHub Actions CI |

---

## Appendix 1 — TAK-X Format Specification §§1–3

| ID | Requirement Area | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| App1-A1 | Range decode integrity checks (`codec:1860-1929`) | Closed (code) | `0a9b6c8` | `range_decode_integrity_and_fallback_and_write_errors` | Reconciled with `App1-A2`: trailing corrupt SeekTable falls back cleanly while unknown/corrupt in-range chunks throw |
| App1-A2 | Seek fallback `clear()` & subtraction offset check (`codec:1579,1731,1759`) | Closed (code) | `0a9b6c8` | `range_decode_integrity_and_fallback_and_write_errors` | `takx_in.clear()` & `corr_in->clear()` before linear fallback |
| App1-A3 | Encoder payload/metadata/tag caps (`codec:386,419,467`) | Closed (code) | `0a9b6c8` | `encoder_and_metadata_caps_enforced` | Validated before emitting any byte |
| App1-A4 | Policy for streams > 11,184,808 frames | Closed (code) | `0a9b6c8` | `encoder_and_metadata_caps_enforced` | Omit SeekTable & clear `HasSeekTable` in header |
| App1-B1 | `WaveMeta` subtraction check (`codec:2127,1958`) | Closed (code) | `53d708d` | `wavemeta_64bit_wrap_rejected_main_and_sidecar` | Spec updated in §5; invalid vectors added in §4 |
| App1-B2 | Legacy NLMS AVX2/scalar `E` parity (`takx_nlms.cpp:350-355`) | Closed (code) | `0a9b6c8` | `simd_vs_scalar_differential_all_kernels` | Normative exact 64-bit sum; legacy vector added in §4 |
| App1-B3 | `takx_predictor.cpp:803` subtraction length checks | Closed (code) | `53d708d` | `length_wrap_32bit_rejected` | All `decode_int_frame` reads via `ByteReader` |
| App1-B4 | `ExactFile` flag only when tail captured (`codec:1155-1156`) | Closed (code) | `0a9b6c8` | `exact_file_flag_and_tkx1_rejection` | Fails `--strict-archival` when tail uncaptured |
| App1-B5 | Write zero MD5 in footer when `write_md5 == false` (`codec:1448`) | Closed (code) | `0a9b6c8` | `md5_rules_and_crc_before_header_checks` | Footer bytes `25..40` stay zero; sidecar still carries digests |
| App1-B6 | Per-type chunk caps in `inspect_stream` & range decode (`codec:1556,1869`) | Closed (code) | `0a9b6c8` | `range_decode_integrity_and_fallback_and_write_errors` | 256 MiB for `WaveMeta`, 64 MiB for all other types |
| App1-B7 | `expand_parcor_levinson` signed overflow (`takx_lpc.cpp:282-296`) | Closed (code) | `53d708d` | `levinson_and_dense_lpc_signed_overflow_safe` | `Int128` + reject `\|a[j]\| > 2^44`; spec updated in §5 |
| App1-B8 | Scalar dense LPC signed overflow (`takx_subframe.cpp:675`, `takx_lpc.cpp:547,846`) | Closed (code) | `53d708d` | `levinson_and_dense_lpc_signed_overflow_safe` | Exact `Int128` accumulation; spec updated in §5 |
| App1-D1 | Remove `"TKX1"` from `is_takx_magic` / transcoder / header | Closed (code) | `0a9b6c8` | `exact_file_flag_and_tkx1_rejection` | `"TKX2"` only |
| App1-D2 | Legacy `run_nlms` encode direction retained solely as test helper | Closed (code) | `0a9b6c8` | `simd_vs_scalar_differential_all_kernels` | Used by differential & invertibility tests |
| App1-E1 | Fix vacuous header tests in `test_headers_and_seek.cpp` (recompute CRC) | Closed (code) | `160e413` | `takx_malformed_header_and_chunk_rejection` | Recomputes CRC, asserts exact substrings, adds bps/lossyQ/bit6 |
| App1-E2 | Container rejection unit tests with valid CRCs | Closed (code) | `160e413` | `container_rejection_with_valid_crcs` | Unknown chunks, caps, n_samples, footer, SeekTable, TagMeta |
| App1-E3 | Frame-level rejection unit tests (`decode_int_frame` rules) | Closed (code) | `160e413` | `int_frame_level_rejection_rules` | Covers every rule in spec lines 191–311 with exact message checks |
| App1-E4 | Known-answer arithmetic unit tests (PARCOR, Levinson, FIR, NLMS, Huber) | Closed (code) | `160e413` | `known_answer_predictor_arithmetic_from_spec` | Expected outputs generated independently by `tests/reference_decoder.py` |
| App1-E5 | Direct scalar vs AVX2 differential unit tests | Closed (code) | `0a9b6c8` | `simd_vs_scalar_differential_all_kernels` | Edge FIR, dense LPC, Huber, legacy NLMS, TAK subframe |
| App1-E6 | Valid conformance vectors for all missing §§1–3 features | Closed (code) | `160e413` | `test_conformance.py` (414/414), `reference_decoder.py` (128/128) | 25 valid vectors covering every feature + automated feature verification |
| App1-E7 | Fix `test_predictors.cpp:159-166` (modes 1–3 with parent on mode 3) | Closed (code) | `0a9b6c8` | `nlms_legacy_and_v21_huber_nlms_exact_invertibility` | Iterates modes 1..3 with parent on mode 3 |
| App1-E8 | `test_conformance.py` exact expected error text check | Closed (code) | `160e413` | `test_conformance.py` (414/414) | Asserts `returncode == 1` and `expected_error` in stderr |
| App1-F1 | Spec line 144: SeekTable cap `count <= 11,184,808` | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §2.3, `tests/reference_decoder.py` | Cap `11,184,808`; encoder omits table & clears `HasSeekTable` |
| App1-F2 | Spec line 116: overflow-free `WaveMeta` check | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §2.3, `tests/reference_decoder.py` | `head_len <= PayloadLength - 16`, `tail_len == PayloadLength - 16 - head_len` |
| App1-F3 | Spec §1.1 & line 386: `/` truncates toward zero | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §§1.1, 3.5 | Defined in §1.1 and cited in legacy NLMS |
| App1-F4 | Spec lines 343–362, 459: Levinson & LPC overflow rules | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §§3.4, 3.5 | Exact 128-bit/arbitrary precision; reject Levinson `\|a[k]\| > 2^44` & LPC `\|v\| > 2^42` |
| App1-F5 | Spec line 383: normative 64-bit `E` in legacy NLMS | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §3.5 | Normative exact 64-bit unsigned sum across all architectures |
| App1-F6 | Spec line 62: chunk order, multiplicity & `WaveMeta` placement | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §2 | Canonical order, repeat semantics, `WaveMeta` before first frame |
| App1-F7 | Spec lines 63, 137: trailing bytes after footer / `FrameBody` | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §§2, 2.3 | Ignored on sequential decode; not emitted by encoders |
| App1-F8 | Spec lines 78–79: `LossyQuality` & reserved header bytes | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §2.1 | `LossyQuality` validated only when `Lossy` set; reserved ignored |
| App1-F9 | Spec lines 89, 111–112: `ExactFile` reconstruction rule | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §2.3 | `head \|\| PCM \|\| tail` vs synthesized WAV/RF64; `.takxc` precedence |
| App1-F10 | Spec lines 175–178: range decode without usable SeekTable | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §2.5 | Linear-scan fallback, scan CRC/type checks, non-seekable path |
| App1-F11 | Spec lines 204, 216: Mode 6 edges' `parent`/`child` & planes | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §3.1 | Validated on parse, ignored on lifting steps; explicit plane mapping |
| App1-F12 | Spec line 249: `all_zero` other `ch_hdr` bits | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §3.3 | Bits `1..7` ignored when `all_zero == 1` |
| App1-F13 | Spec lines 224, 288–300: ignored bits (`is_direct`, `n_taps==0`, `nbytes` padding) | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §§3.1, 3.3 | Documented explicitly |
| App1-F14 | Spec line 406: `mu_q10`, `T`, `is_cross` definitions | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §3.5 | Explicit lookup definitions added |
| App1-F15 | Spec line 454: progressive fallback wording | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §3.5 | Covers direct LPC and any subframe with `pos > 0` |
| App1-F16 | Spec lines 100, 235: `0x11` rejected in `.takx`; safety limit placement | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §§2.2, 3.1 | `0x11` explicitly rejected in `.takx`; safety limit covers both tap cases |
| App1-F17 | Spec line 7: qualify/verify verbatim match claim | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` intro | Verified via conformance suite & independent reference decoder |

---

## Appendix 2 — TAK-X Format Specification §§4–8

| ID | Requirement Area | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| App2-A1 | Verify PCM MD5 on every full `takc -d` by default | Closed (code) | `0a9b6c8` | `md5_rules_and_crc_before_header_checks` | `opts.verify_md5 = seek_spec.empty()` in `takc_takx.cpp` |
| App2-A2 | Always verify sidecar digests when `.takxc` attached | Closed (code) | `0a9b6c8` | `md5_rules_and_crc_before_header_checks` | Verified regardless of main `HasMd5` flag |
| App2-A3 | Seek branch frame alignment, continuity & exact sample count | Closed (code) | `0a9b6c8` | `range_decode_integrity_and_fallback_and_write_errors` | Same as `App1-A1` |
| App2-B1 | `WaveMeta` subtraction check (main + sidecar) | Closed (code) | `53d708d` | `wavemeta_64bit_wrap_rejected_main_and_sidecar` | Same as `App1-B1` |
| App2-B2 | Sidecar `--seek` chunk skip cap & CRC verification | Closed (code) | `53d708d` | `sidecar_seek_skip_oversized_length_no_hang` | Rejects unknown/oversized chunks & verifies CRC |
| App2-B3 | Rice quotient limit `q == 4096` accepted | Closed (code) | `0a9b6c8` | `golomb_rice_q_4096_boundary` | Accepts `4096`, rejects `4097` |
| App2-B4 | Replace all `std::abs(v) > kSampleSafetyLimit` checks | Closed (code) | `53d708d` | `int64_min_residual_rejected_int_and_float32` | Uses `takx::exceeds_safety_limit()` everywhere |
| App2-B5 | 32-bit length wrap checks (`takx_float`, `takx_predictor`, `takx_codec`) | Closed (code) | `53d708d` | `length_wrap_32bit_rejected` | Uses `takx::ByteReader` everywhere |
| App2-B6 | Audio frame CRC verification order vs pseudocode | Closed (code) | `0a9b6c8` | `md5_rules_and_crc_before_header_checks` | CRC verified before header checks on audio & sidecar frames |
| App2-B7 | `inspect_stream` 64 MiB cap for `TagMeta` | Closed (code) | `0a9b6c8` | `range_decode_integrity_and_fallback_and_write_errors` | Same as `App1-B6` |
| App2-B8 | Footer MD5 zeros when `write_md5 == false` | Closed (code) | `0a9b6c8` | `md5_rules_and_crc_before_header_checks` | Same as `App1-B5` |
| App2-D1 | Mode 4 conformance vectors (synthetic labeled clearly) | Closed (code) | `160e413` | `synthetic_v2_mode4_mod012_row3_15` (`synthetic: true`) | Covers `mod_mode` 0/1/2 and row `(3,15)` |
| App2-D2 | `decode_residuals_i32` documented as test-only or removed | Closed (code) | `0a9b6c8` | `rans_roundtrip_all_modes_and_edge_lengths` | Removed silently truncating `decode_residuals_i32` |
| App2-D3 | Remove `"TKX1"` acceptance | Closed (code) | `0a9b6c8` | `exact_file_flag_and_tkx1_rejection` | Same as `App1-D1` |
| App2-E1 | Invalid vectors for all 71+ §8 conditions with expected error text | Closed (code) | `160e413` | `test_conformance.py` (414/414), `reference_decoder.py` (128/128) | Complete `R8.1`–`R8.96` coverage (96 invalid vectors, exit code 1 + error text) |
| App2-E2 | Invalid float vectors (mode, `exp_shift`, `mant_tz`, truncation) | Closed (code) | `160e413` | `r8_77`..`r8_81` in `tests/conformance/invalid/` | Verified by both `takc` and `reference_decoder.py` |
| App2-E3 | Non-zero hybrid correction vector + Float32/64 hybrid + hybrid seek | Closed (code) | `160e413` | `hybrid_lossy3`, `hybrid_float32_lossy2`, `hybrid_float64_lossy2`, `hybrid_multiframe_seek` | Asserts `lossy_sha256 != lossless_sha256` on all 4 |
| App2-E4 | Valid vectors covering all missing §§4–6 features + manifest tags | Closed (code) | `160e413` | `test_conformance.py` (`detect_stream_features`) | Fails if any declared feature disappears on regeneration |
| App2-E5 | Fix vacuous header tests (`test_headers_and_seek.cpp`) | Closed (code) | `160e413` | `takx_malformed_header_and_chunk_rejection` | Same as `App1-E1` |
| App2-E6 | Expanded `test_rans.cpp` unit tests | Closed (code) | `160e413` | `rans_exhaustive_edge_and_rejection_cases` | All Mode 3/4/5 edge, escape, trajectory & underrun checks + Rice `q` |
| App2-E7 | Expanded `test_sanitizers.py` (`.takxc`, Float32/64, structured lengths) + libFuzzer | Closed (verified) | `160e413` | Local Clang 23 ASan+UBSan: `cpp_unit_tests` (40/40), `conformance_vectors` (414/414), `fuzz_corpus_replay_{takx,tak,io}` (245/245), `test_sanitizers.py` (34/34, 300 fuzz streams, `san_hits=0`) | Live ASan+UBSan fully verified locally; remote CI remains disabled per owner directive |
| App2-E8 | Sidecar rejection unit tests with repaired CRCs | Closed (code) | `160e413` | `sidecar_rejection_with_repaired_crcs` | All header/footer/alignment/swapped/unknown-chunk checks |
| App2-F1 | Normative rANS tables (`docs/takx_rans_tables.json` + SHA-256 + check) | Closed (spec) | `85f8dcb` | `tools/check_docs.py` (`check_rans_tables`), `docs/takx_rans_tables.json` | 7,680 values exported, SHA-256 verified against headers & spec |
| App2-F2 | Mode 4 row `(3,15)` slots 4076..4095 triple definition | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §4.3 | Defined as `(sym=0, freq=1, bias=0)`, unreachable in valid streams |
| App2-F3 | Explicit `[shape][lut_idx]` & consistent scale index naming | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §§4.3, 4.4 | Unified `base_scale` / `scale` / `lut_idx` naming |
| App2-F4 | Specify `.takxc` container layout (`WaveMeta`/`SeekTable`/order/caps) | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §6.1, `takx_codec.cpp` | Unknown `.takxc` chunks rejected on both sequential & `--seek` |
| App2-F5 | Consistent MD5 rules across spec §§6.3, 7, 8 | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §§1.4, 2.4, 6.4, 7, 8 | Matches §2 implementation across all sections |
| App2-F6 | Overflow-free `WaveMeta` rule in spec line 116 | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §2.3 | Same as `App1-F2` |
| App2-F7 | Float conventions (RNE, modular casts, trailing bytes) | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §5 | IEEE-754 RNE, modular `u32`/`u64`, trailing bytes ignored |
| App2-F8 | Numbered complete §8 rejection checklist (incl. float/sidecar/meta) | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §8 (`R8.1`–`R8.96`) | 96 numbered rejection rules mapped to `reference_decoder.py` |
| App2-F9 | Seek branch in spec §7 / §2.5 | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §§2.5, 7 | Complete seek & fallback rules |
| App2-F10 | Decoder memory bound & trailing data after footer | Closed (spec) | `85f8dcb` | `docs/TAKX_FORMAT.md` §§2, 7 | Documented in-flight memory bound & trailing byte behavior |
| PartB-Ref | Independent Python reference decoder (`tests/reference_decoder.py`) | Closed (code+spec) | `85f8dcb` | `reference_decoder_conformance` CTest (19/19 PASS), `test_takx.py` | Zero shared code with `src/`; verifies full & seek bit-exactness |

---

## Appendix 3 — Product Claims, CLI, I/O, TAK 2.3.3 Compat & Licensing

| ID | Requirement Area | Status | Commit | Guarding Test / Vector | Decision / Notes |
|---|---|---|---|---|---|
| App3-A1 | Install license files (`LICENSE`, `LICENSE-LGPL-2.1`, `NOTICE`) + MIT component split | Closed (code) | `bc90b58` | `CMakeLists.txt` (`takx_mit` / `takx_compat`), `ci.yml` | Installs licenses into `share/licenses/takx`; verified zero LGPL files in `takx_mit` |
| App3-A2 | Document CLI exit codes (`0` / `1`) in README + tests | Closed (code) | `4caec89` | `README.md`, `takdecomp_matrix.sh`, `test_tak_compat_extended.py` | Documents `0` success / `1` error (incl. declined/non-interactive overwrite) |
| App3-A3 | `docs/TAK_FORMAT.md`: "Extensions written by this implementation" | Closed (spec) | `4caec89` | `docs/TAK_FORMAT.md` | Documents `TKST`, 43-byte `TAKC`, `-lossy`, encoder limits (1–6 ch, 6–192 kHz), `Takc.exe` behavior |
| App3-A4 | Print APEv2 tags in `do_file_info` for `.tak` | Closed (code) | `4caec89` | `test_multiformat.py` (`-fi base16.tak` asserts `Test Artist`) | `do_file_info` prints extracted APEv2 tags |
| App3-A5 | README: "IMA-ADPCM read/write, MS-ADPCM read, WAV only" | Closed (spec) | `4caec89` | `README.md` | Format matrix updated to match `audio_transcoder.cpp` |
| App3-B1 | Reject `ch > 32` before IMA-ADPCM decode (`pcm_containers.cpp:356`) | Closed (code) | `53d708d` | `io_containers_memory_safety_and_hangs` | Checked at `fmt ` parse |
| App3-B2 | Reject RF64 `ds64` data size exceeding file size (`pcm_containers.cpp:307-310`) | Closed (code) | `53d708d` | `io_containers_memory_safety_and_hangs` | Rejects when `ds64_data_sz > remaining` |
| App3-B3 | Validate WAV/Wave64/CAF `channels`, `bps`, `block_align`, tags | Closed (code) | `53d708d` | `io_containers_memory_safety_and_hangs` | Enforced across WAV, Wave64, CAF |
| App3-B4 | Reject `ch == 0` on G.711 WAV (`pcm_containers.cpp:343-346`) | Closed (code) | `53d708d` | `io_containers_memory_safety_and_hangs` | Checked at `fmt ` parse |
| App3-B5 | Cap `reserve()` in `native_flac.cpp:400` and `native_qoa.cpp:73` | Closed (code) | `53d708d` | `io_containers_memory_safety_and_hangs` | Capped by `min(size * 16, 64 MiB)` |
| App3-B6 | Fix GCC `-Warray-bounds` (`seek_index.hpp`) & enforce `-Werror`/`/WX` | Closed (code) | `53d708d`, `4b13ec7` | `length_wrap_32bit_rejected`, `-DTAKX_WERROR=ON` | `seek_index.hpp` fixed; `TAKX_WERROR` enabled in CI |
| App3-B7 | Split `simd_dot.hpp` (MIT -> `include/takx/simd_primitives.hpp`, TAK -> LGPL) | Closed (code) | `bc90b58` | `tools/check_docs.py` (`check_mit_library_purity`), `takx_unit_tests` | `simd_dot.hpp` restored to LGPL; `simd_primitives.hpp`, `worker_pool.hpp`, `psycho.hpp` moved to `include/takx/` |
| App3-B8 | Align `.tak` `-t` vs `-md5` documentation (`README.md:243`, `--help`) | Closed (spec) | `4caec89` | `README.md`, `takdecomp_matrix.sh` | Clarifies `.tak -t` checks CRCs and `-md5` adds PCM digest; `.takx` verifies both |
| App3-B9 | Non-zero exit on declined / non-interactive overwrite prompt (`takc.cpp:579`) | Closed (code) | `4caec89` | `takdecomp_matrix.sh`, `test_tak_compat_extended.py` | Exits `1` and preserves destination on declined or non-interactive stdin |
| App3-B10 | Reject non-TAK output extension in encode mode unless `-tak`/`-x` explicit | Closed (code) | `4caec89` | `takdecomp_matrix.sh`, `test_tak_compat_extended.py` | Exits `1` with message naming the two-step conversion route |
| App3-B11 | Fix `takc --seek=... in.tak out.takx` (`check_md5 = seek_spec.empty()`) | Closed (code) | `4caec89` | `test_tak_compat_extended.py` (`--seek=1000:5000`) | Skips full-stream MD5 on partial range cross-transcode |
| App3-B12 | Atomic temp-file / cleanup guard on every output path | Closed (verified) | `4caec89` | `test_tak_compat_extended.py` (81/81 incl. D10 failed TAK `-overwrite`), `tak_encoder.cpp`, `takc_compat_encode.cpp`, `takx_encode.cpp`, `takx_decode.cpp`, `audio_transcoder.cpp`, `ffmpeg_bridge.cpp` | Unique sibling temp files + flush + `std::filesystem::rename` without pre-deleting destination |
| App3-B13 | Unify `-tn` max across code, `--help`, and README | Closed (code) | `4caec89` | `test_tak_compat_extended.py`, `takc.cpp`, `README.md` | Unified to `0/Auto/Max` or `1..64` everywhere |
| App3-B14 | `write_raw_stream` int/float conversion or clean rejection + `.ulaw`/`.alaw` rule | Closed (code) | `4caec89` | `test_tak_compat_extended.py` (`--raw=44100:2:f32le`, `.ulaw` guard) | `write_raw_stream` converts between int & float; raw `.ulaw`/`.alaw` input requires `--raw` |
| App3-B15 | Align `.takx` -> `.tak` pre-check (`1..6 ch`, `6000..192000 Hz`) | Closed (code) | `4caec89` | `test_tak_compat_extended.py` (8-ch `.takx` -> `.tak`) | Reports actual TAK 2.3.3 encoder limits before decoding |
| App3-B16 | Unify `--max-decode-taps` range across help, parser, error | Closed (code) | `4caec89` | `test_tak_compat_extended.py`, `takc.cpp` | Unified to `0` (preset default) or `4..256` |
| App3-B17 | Fix `docs/EXPERIMENTS.md` arithmetic/coverage/historical function names | Closed (spec) | `103d747` | `tools/check_docs.py` (recomputes E001, E008, E010) | E001 `25.8%`, E002 `34.7%`, E004 `44.1-192 kHz`, E008 `575 581`/`+7.5%`, E009/E010 fixed |
| App3-B18 | Fix `docs/TAK_FORMAT.md:44` ("50 coding modes + mode 0") | Closed (spec) | `4caec89` | `docs/TAK_FORMAT.md` | Updated wording and removed evaluative phrasing |
| App3-B19 | Fix `NOTICE` & `README` SPDX wording + copyright lines on 22 files + QOA attribution | Closed (code) | `bc90b58`, `4caec89` | `tools/check_docs.py` (`check_spdx`), `NOTICE`, `README.md`, `native_qoa.cpp` | Added all 22 copyright headers, QOA attribution, licensing evidence table, LGPL §6 notice |
| App3-B20 | Clarify README `--extended` verification & threading notes | Closed (spec) | `4caec89` | `README.md` | States auto-threading for encode speeds and real codec probing for Table 3 |
| App3-C1 | `benchmark.py` TAK 2.3.3 column from real attempt instead of stub | Closed (verified) | `103d747` | Local `tools/benchmark.py --extended --json` (7/7 verified bit-exact) | Invokes `takc -e -tak` + decode verification; reports `Unsupported` only on refusal/mismatch |
| App3-C2 | `benchmark.py` FLAC/WavPack real attempt + lossless verification + JSON output | Closed (verified) | `103d747` | Local `tools/benchmark.py --extended` & seeded `anoisesrc=seed=42` synthetic benchmark, `docs/assets/benchmark_*.json`, `tools/check_docs.py` | Real probing caught bit-exact FFmpeg FLAC/WavPack DAW-stem round-trips; updated Table 2 & Table 3 JSON/README |
| App3-D1 | Wire or remove unreferenced `FrameEncoder` | Closed (verified) | `4caec89` | `tak233_frame_encoder_roundtrip_and_validation`, `test_tak_compat_extended.py` (D5 8-bit 96 kHz `-p4 -lossy2 -c`), `tak_encoder.cpp` | Wired `FrameEncoder` into `encode_stream_impl` with unconditional `corr_cfg.frame_size_limit = frame_samples` |
| App3-D2 | Remove stale `verify_lossy_encoded` declaration (`takc_cli.hpp:204`) | Closed (code) | `4caec89` | `src/cli/takc_cli.hpp` | Removed stale declaration |
| App3-E1 | Expand `test_sanitizers.py` seeds & structured mutants + libFuzzer targets | Closed (verified) | `160e413` | Local Clang 23 ASan+UBSan: `test_sanitizers.py` (34/34, 300 fuzz streams, `san_hits=0`), 245 corpus replays, 414 conformance, 40 unit tests | Verified locally with zero ASan/UBSan findings; `fuzz.yml` ready when CI resumes |
| App3-E2 | TAK 2.3.3 `--seek` tests (`-st`, sync-search, hybrid `.tak`+`.takc`) | Closed (code) | `103d747` | `tests/test_tak_compat_extended.py` (`tak_compat_extended` CTest) | Tests inside-first, cross-frame, end-of-stream, `-st`, sync-search, and hybrid seek |
| App3-E3 | Reference `Takc.exe` check on `-st` & `-lossy3` main stream | Closed (code) | `103d747` | `tests/takdecomp_matrix.sh`, verified locally against Reference `Takc.exe` 2.3.3 | Verified `Takc.exe -t` & `-d` accept `-st` (`TKST`), `-lossy3`, and `-p5` with bit-identical PCM |
| App3-E4 | TAK 2.3.3 thread determinism tests (`-tn1`, `-tn4`, `-tn8`) | Closed (code) | `103d747` | `tests/test_tak_compat_extended.py` | Byte-identical `.tak` encode across `-tn1/-tn4/-tn8` and `.wav` decode `-tn1/-tn8` |
| App3-E5 | Non-zero hybrid conformance vector assertion | Closed (code) | `160e413` | `test_conformance.py`, `generate_vectors.py` | Same as `App2-E3` |
| App3-E6 | Presets `-p0e`..`-p4m`, `-pMax`, `-p5` round-trip tests | Closed (code) | `103d747` | `tests/test_tak_compat_extended.py` | All 17 presets round-tripped in TAK 2.3.3 & TAK-X + Reference `Takc.exe` check |
| App3-E7 | Missing CLI option tests (`--in-format`, `-fsl#`, `-wm46`, `-c`, `-noc`, tags, 8/32-bit) | Closed (code) | `103d747` | `tests/test_tak_compat_extended.py` | Full option + 8/32-bit native containers + `.ape`/`.shn` probe |
| App3-E8 | `test_multiformat.py:389` explicit SKIP/fail when FFmpeg encoder missing | Closed (code) | `103d747` | `tests/test_multiformat.py` | Prints `[SKIP]` and tracks `SKIP=` count in summary |
| App3-E9 | `TAKX_DISABLE_SIMD` scalar x86 verification mode | Closed (code) | `0a9b6c8` | `simd_vs_scalar_differential_all_kernels`, `test_conformance.py` (`TAKX_DISABLE_SIMD=1`) | Runtime env & API switch in SIMD dispatch |
| App3-E10 | `UBSAN_OPTIONS=halt_on_error=1` on unit tests in sanitizer job | Closed (code) | `4b13ec7` | `.github/workflows/ci.yml` (`sanitizers`) | Set `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1` |
| App3-E11 | QOA full-scale square wave encode test & `int64_t` overflow fix | Closed (code) | `53d708d` | `io_containers_memory_safety_and_hangs` | `native_qoa.cpp:173` promoted to `int64_t` |
| App3-F1 | Public header docs (`takx_codec.hpp`, `audio_transcoder.hpp`: throws, cleanup, threads, ABI) | Closed (spec) | `4caec89` | `include/takx/takx_codec.hpp`, `include/tak_io/audio_transcoder.hpp` | Documented exceptions, atomic cleanup, thread safety, static-lib ABI policy |
| App3-F2 | Complete README CLI table (incl. TAK-X no-ops) | Closed (spec) | `4caec89` | `README.md` | Every accepted option documented, including TAK-X no-op flags |
| App3-F3 | README format matrix notes (to/from TAK/TAK-X, in-memory, TAK limits) | Closed (spec) | `4caec89` | `README.md` | Explicit scope, memory behavior, and TAK 2.3.3 limits |
| App3-F4 | `SECURITY.md` non-absolute wording | Closed (code) | `53d708d` | `SECURITY.md` | Same as `A1-11` |
| App3-F5 | `EXPERIMENTS.md:581` define "bit-identical" as decoded PCM | Closed (spec) | `103d747` | `docs/EXPERIMENTS.md` | Same as `App3-B17` |
| App3-Misc-1 | Fixture provenance script (`tests/regenerate_ref_fixtures.py`) & `NOTICE` evidence table | Closed (code) | `bc90b58` | `tests/regenerate_ref_fixtures.py`, `tests/fixtures/README.md`, `NOTICE` | Pinned `Takc.exe` SHA-256; all 11 ref `.tak` regenerated from MIT WAVs |
| App3-Misc-2 | Deterministic stream-hash manifest & `llvm-cov` coverage reporting + README drift check | Closed (verified) | `103d747` | `tests/test_stream_hashes.py` (74/74), local Clang 23 `llvm-cov` (12/12 CTest: 89.21% lines / 94.76% funcs / 86.96% regions / 76.96% branches; `takx_core` 96.05% lines), `docs/assets/coverage_summary.json`, `tools/check_docs.py` | Switched `ci.yml` `coverage` job to `RelWithDebInfo` after local `-O0` run caught 1500s CTest timeout; published figures in `README.md` with drift check |
| App3-Misc-3 | Windows `SearchPathW` & UTF-8 CLI (`wmain` + manifest), README polish (<90w intro + badges + macOS x64), neutral comments, `trace.hpp` path | Closed (code) | `4caec89` | `test_tak_compat_extended.py` (79/79 incl. UTF-8 filename), `tools/check_docs.py` (`check_promotional_phrases`), `ffmpeg_bridge.cpp` | All §10 & §11 polish items complete |
| App3-Misc-4 | Pure-move split of `takx_rans.hpp`, `tak_encoder.cpp`, `takx_codec.cpp` | Closed (verified) | `10dd280` | `stream_hash_manifest` (74/74), `cpp_unit_tests` (40/40), `test_conformance.py` (414/414), `test_decoder_matrix.py` (270/270), `test_roundtrip.py` (810/810), `test_encoder_matrix.py` (810/810), `takdecomp_matrix.sh` (69/69), `test_loud_stereo.py` (48/48) | Split along clean module seams; zero bitstream drift across all 2,007 TAK 2.3.3 reference & round-trip checks |
| A12-Release | Prepare `2.2.0` (`version.hpp`, `CHANGELOG.md` Security & spec notes, `README.md`, `check_docs.py --tag v2.2.0`) | Closed (verified) | `348a597` | `tools/check_docs.py --tag v2.2.0` + full local verification suite (ASan+UBSan, 44/44 clang-tidy, 12/12 llvm-cov, 2,007 ref/roundtrip matrix checks, 446/446 conformance incl. pinned `v2.1.1` vectors, LF `.gitattributes`, consumers, benchmarks) | Merged to `main` per owner directive with GitHub Actions disabled |
