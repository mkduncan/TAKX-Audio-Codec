# Experiment registry

Numbered records of measured encoder/decoder experiments. Every entry states
the hypothesis, the change, the measurement method, the result, and the
conclusion. Negative and inconclusive results are kept.

Baselines in the historical entries (E001–E008) were measured on the original
vendored `takdecomp/` build and Thomas Becker's proprietary reference binary
`Takc.exe` (TAKC 2.3.3, 32-bit; not distributed in this repository—supply a
local path via `TAKC_EXE` or let `.github/workflows/matrix_compat.yml` download
and verify it in CI). After the repository reorganization, the former
`takdecomp/src/core/` sources live under `src/tak_compat/` and
`include/tak_{decoder,encoder}/`, and `research/trace_bits.py` lives at
`tools/trace_bits.py`. Both encoders target the TAK 2.3.3 bitstream family, so
a size difference is an encoder difference, not a format difference.

Unless stated otherwise in E001–E008, sizes are `.tak` file bytes for
`tests/fixtures/wavs/*.wav` encoded at the given preset, and audio identity is
verified by decoding with *both* this decoder and the reference decoder and
comparing the resulting WAVs byte for byte with the source.

Hosts / toolchains by entry:
- **E001–E008:** Windows, LLVM Clang 20, Ninja Release (`-O3` CMake defaults).
- **E009–E010:** Windows (`11th Gen Intel(R) Core(TM) i5-1135G7 @ 2.40GHz`, 4c/8t AVX2), LLVM Clang 23 Release, C++20.
- **[README.md](../README.md#benchmarks) (current canonical numbers):** Rerun on the same `i5-1135G7` host via `tools/benchmark.py` with `takc 2.1.0` (Clang 23 Release), `Takc.exe 2.3.3`, and `FFmpeg 9.0.2`.

---

## E001 — Baseline: size and throughput vs official TAK

**Method.** Encode each fixture with this encoder (`-p0`, `-p2`, `-p4`) and with
`Takc.exe` (`-p0`, `-p2`, `-p4`), then compare file sizes. `-p2` is the
reference default and the preset both CLIs document; the comparison is at
matched preset labels, which is the only comparable axis available (the search
ladders differ; see E002).

**Result (bytes, `-p2`).**

| fixture | this encoder | official TAK -p2 | delta |
| --- | ---: | ---: | ---: |
| loud_st | 31 705 | 37 295 | -15.0% |
| my_s16_44_6ch | 99 674 | 84 818 | +17.5% |
| my_s16_44_mono | 75 993 | 60 005 | +26.7% |
| my_s16_44_st | 288 486 | 228 897 | +26.0% |
| my_s16_8k_mono | 17 550 | 17 399 | +0.9% |
| my_s24_44_st | 188 675 | 127 367 | +48.1% |
| quiet_st | 21 889 | 19 800 | +10.6% |

Totals: 723 972 bytes here vs 575 581 bytes for the reference, i.e. **21.1%
larger** in aggregate at `-p2`. Encode time for `my_s16_44_st` (88 200 samples,
stereo, 44.1 kHz): 1.39 s here vs 0.022 s reference; decode time 0.028 s vs
0.028 s.

**Conclusion.** The vendored encoder is not a competitive TAK encoder; it is a
correct one. Decoding is already at parity, so the defect is encoder-side
search/modelling, and Track A has real headroom. The largest gaps are 24-bit
(+48%) and ordinary 44.1 kHz stereo/mono (+26%), which points at residual
modelling rather than at the container.

**Note on presets (at E001 baseline).** At the time of E001, this CLI's `-p#`
ladder was its own (`-p4` and `-p5` did not mean what the reference's `-p4` and
`-p4m`/`-pMax` meant, and `-p#m`/`-p#e` evaluation suffixes were rejected).
Cross-encoder comparisons in E001–E008 must therefore be read by what the
encoder searched, not by the label. *(Later resolved: `-p#e`, `-p#m`, `-pMax`,
and `-p5` are now implemented in both TAK 2.3.3 and TAK-X modes; see E010 and
"Current Status & Open Questions" below.)*

---

## E002 — Raised filter-order search buys almost nothing

**Hypothesis.** The size gap is caused by the encoder limiting predictor order
(`max_filter_order_idx`), so allowing the full TAK order range (up to 256 taps)
and the quantized-coefficient coordinate descent should close much of it.

**Method.** Encode `my_s16_44_st`, `my_s24_44_st` and `my_s16_44_mono` at
`-p2` (orders 4-8), `-p4` (orders 4-80), `-p5` (orders up to 256) and `-pMax`
(orders up to 256 plus coordinate descent on quantized coefficients).

**Result.**

| fixture | -p2 | -p4 | -p5 | -pMax |
| --- | ---: | ---: | ---: | ---: |
| my_s16_44_st | 288 486 | 287 140 | 286 874 | 286 741 |
| my_s24_44_st | 188 675 | 172 750 | 172 164 | 171 547 |
| my_s16_44_mono | 75 993 | 75 752 | 75 623 | 75 604 |

**Conclusion rejected the hypothesis.** From the largest order/preset jump
(orders 4-8 to orders up to 256 with coefficient descent) the gains are 0.6%,
9.1% and 0.5% — real but far from the 21% aggregate gap, and the 24-bit case
still finishes 37% above the reference. Predictor order and coefficient
precision are therefore not the dominant term. The likely dominant terms are
the residue representation (windowed/adaptive modelling) and frame/subframe
segmentation. E003 attacks the first.

---

## E003 — Per-window adaptive residual partitioning (implemented)

**Hypothesis.** The TAK residue syntax has two forms: one entropy mode for a
whole block, or a partitioned form in which the block is cut into
`uval`-sample windows whose modes are coded as a delta chain (1 bit for "same
mode", 2 bits for +/-1, 4-6 bits for +/-2..4, 12 bits absolute). This decoder
already parsed both, but the encoder only ever emitted the single-mode form, so
every nonstationary block paid one mode for its loudest passage. Emitting the
partitioned form, choosing it only when its exact bit cost is lower, should
shrink streams without any decoder-side cost.

**Change.**
`src/tak_compat/tak_encoder_entropy.cpp` (then `takdecomp/src/core/tak_encoder_entropy.cpp`): replaced the unused
`plan_residues_partition` with `plan_residues`, an exact dynamic program over
(window, mode) that mirrors `decode_residues`'s window layout
(`uval = base_align << shift`, last-window `rval` adjustment) and transition
costs, plus `write_residues`, which emits whichever of the two forms is
cheaper. Mode 0 (a zero block) is now used for all-zero residuals.
`tak_encoder_subframe.cpp` derives `uval` exactly as the decoder does and routes
every residue block (warmup, filter residuals, unfiltered subframe) through it.

**Method.** Encode the seven fixtures at `-p2`; decode each stream with this
decoder and with the reference `Takc.exe`; compare both outputs byte for byte
with the source. Run `tests/takdecomp_matrix.sh` in full.

**Result.**

| fixture | before | after | change | reference -p2 |
| --- | ---: | ---: | ---: | ---: |
| loud_st | 31 705 | 31 685 | -0.06% | 37 295 |
| my_s16_44_6ch | 99 674 | 99 648 | -0.03% | 84 818 |
| my_s16_44_mono | 75 993 | 71 750 | **-5.6%** | 60 005 |
| my_s16_44_st | 288 486 | 274 373 | **-4.9%** | 228 897 |
| my_s16_8k_mono | 17 550 | 17 550 | 0% | 17 399 |
| my_s24_44_st | 188 675 | 180 121 | **-4.5%** | 127 367 |
| quiet_st | 21 889 | 21 889 | 0% | 19 800 |

Aggregate: 723 972 -> 697 016 bytes (**-3.7%**). All streams decode bit-exactly
with both decoders; `takdecomp_matrix.sh` reports `failures: 0`. Decode time is
unchanged (0.028 s for 88 200 samples); the added work is encoder-only.

**Conclusion.** Confirmed for content with time-varying residual statistics;
inert for stationary/synthetic fixtures, where the single mode already wins and
the exact-cost comparison correctly declines the partitioned form. This is
Track A (bitstream-compatible): the reference decoder accepts the streams.

**Limitations.** The subframe *selection* cost model still uses the single-mode
estimate, so a subframe may be chosen because it looks good under one mode when
it would look worse partitioned. Closing that would need plan-aware costs in
`evaluate_subframe` at a large encoder-time cost. The DP search also costs
encoding time (not isolated yet). The synthetic fixtures are short; this needs
a real-music corpus before the -3.7% can be called representative.

---

## E004 — Encoder-time cost of the partitioned search

**Method.** Same source (`my_s16_44_st`, `-p2`), pre-change build versus
post-change build, three alternating runs each. The pre-change build came from
`git stash` on the vendored tree, so both binaries differ only by E003.

**Result.** Pre-change 1.87 s / 1.46 s / 2.04 s (288 486 bytes); post-change
1.63 s / 2.18 s / 2.11 s (274 373 bytes). Wall-clock noise on this host is
+-20%, so the added cost is not resolved above noise at this file size; it is
bounded at roughly +10-15% by the run ordering, and it scales with encoded
blocks rather than with samples, since only written residue blocks pay for the
dynamic program. Decode time is unchanged.

**Conclusion.** The size gain is not bought with a meaningful encoder-time
increase at `-p2` on this fixture; a larger, longer corpus is needed to quote a
percentage. Encoder throughput overall remains poor (E001) for reasons that
predate this change.

**Correctness coverage for E003.** `tests/takdecomp_matrix.sh`: `failures: 0`
(reference cross-check, integrity, `-v`, `-ihs`, encoder validation). Vendored
`test_encoder_matrix.py` was also run to completion against the changed
encoder: **810/810 passed**, covering 8/16/24-bit, 1, 2, and 6 channels, 8 kHz-192 kHz,
and presets p0/p2/p4, with every stream decoded by both this decoder and the
reference decoder. The full `tests/run_all.sh` has not been rerun since the
change (it additionally runs the roundtrip, loud-stereo and decorrelation
suites).

---

## E005 — Where the 24-bit bits go (cause of the +48% gap)

**Question.** E001 showed `my_s24_44_st` at +48.1% while its 16-bit sibling was
at +26.0%. Is some 24-bit-only shift/residual path losing precision or wasting
bits, or is the gap shallow search?

**Method.** Two streams of the same WAV at `-p2`: this encoder's and
`Takc.exe`'s. A decoder-side trace (`TAK_TRACE=1`, `include/tak_decoder/trace.hpp`,
aggregated by `tools/trace_bits.py`—formerly `research/trace_bits.py`) then reports the
exact bit cost of every decoded element - channel header, filter warmup block,
filter descriptors, filter residuals, per-window residue mode chain - from the
*bitstream itself*, so both encoders are measured identically and no encoder
instrumentation can flatter itself. Then an A/B build with the residue-mode
search ceiling raised from 34 to 50 in every cost estimate (six call sites
across `tak_encoder_entropy.cpp`, `tak_encoder_subframe.cpp`,
`tak_encoder_filter.cpp` and `tak_encoder_decorrelate.cpp`), reverted
immediately after the measurement.

**Result: bit budget (bits per coded sample, exact from the streams).**

| | this encoder 24-bit | reference 24-bit | this encoder 16-bit | reference 16-bit |
| --- | ---: | ---: | ---: | ---: |
| bits / coded sample | **24.00** | **16.95** | 12.43 | 10.36 |
| channel header | 288 b | 498 b | 460 b | 1 088 b |
| filter warmup | 5 997 b | 6 609 b | 3 605 b | 13 863 b |
| filter descriptors | 1 452 b | 5 762 b | 1 748 b | 16 974 b |
| filter residuals | 1 431 791 b (99.46%) | 1 004 190 b (98.73%) | 2 187 161 b (99.73%) | 1 796 324 b (98.25%) |

So the loss is **entirely inside the residual entropy coding**: headers, warmup
blocks and filter descriptors together are under 1% of both streams, and this
encoder already spends *less* on them than the reference.

**Result: decisions (from the same trace).**

| | this encoder 24-bit | reference 24-bit |
| --- | --- | --- |
| frame `lpc_mode` | 0 for all 6 channels | 1 for all 12 channels |
| filter order | 8, always | 8/16/24/32 |
| predictor `size` | 6 | 7 |
| `dshift` | 8 or 9 | 9-12 |
| subframes / channel | 4, always | 2 or 3 |
| decorrelation mode | 3, always | 3 |
| residue modes, by bits | 34: 1 354 818 b / 94 windows | 37: 171 413, 39: 154 693, 38: 109 481, 41: 105 744, 36: 84 280, 33: 78 212, ... |

The residue modes are the tell: ours pile up on mode **34**, which is exactly
the ceiling of every search loop (`kMaxResidueMode = 34` in
`tak_encoder_entropy.cpp`, and `m <= 34` in `evaluate_subframe`,
`evaluate_filter_cost`, `estimate_lpc_cost`, `estimate_entropy_fast`), while
the reference lives in 30-41. A stream choosing its boundary mode is a capped
stream, not an optimised one.

**Result: A/B with the ceiling raised to 50 (temporary, reverted).**

| fixture | ceiling 34 | ceiling 50 | official TAK |
| --- | ---: | ---: | ---: |
| `my_s24_44_st` | 180 121 B | **141 115 B (-21.7%)** | 127 367 B |
| `my_s16_44_st` | 274 373 B | 274 373 B (0.0%) | 228 897 B |

Roundtrip with the raised ceiling is byte-identical to the source WAV. The
16-bit stream does not move at all, which is the control: its optimal modes
never reach the ceiling (they sit in the teens and twenties), so the cap is
invisible there. Post-fix trace of the same fixture: residuals 1 124 969 b
(18.7 bits/sample), modes 36-43 now dominate, subframe count drops to 1 on 4 of
6 channels and decorrelation changes to mode 0 on 2 of 3 frames - the same
undercount was also mis-guiding those decisions, because they are all scored
with the truncated estimator.

**Conclusion - cause.** The 24-bit anomaly is not in the shift path. `dshift`
is chosen correctly (the smallest shift that keeps the int16 filter history
lossless, 8-9 here), `sample_shift` is 0 in both encoders, and the 24-bit-only
overheads are negligible. It is the **residue-mode ceiling of 34 in every
entropy cost estimate**. Residual magnitudes grow with `dshift`, so 24-bit
input needs about 2^8 wider codes and its optimum moves into modes 35-50, which
this encoder never evaluates: it then (a) codes wide residuals with a
near-optimal-but-ceiling-bound mode, and (b) makes subframe, filter and stereo
decorrelation choices with a cost model that is wrong for exactly those blocks.
With the ceiling raised, the 24-bit deficit falls from +41.4% to +10.8%, i.e.
*below* the 16-bit deficit (+19.9%) measured with identical code, so no
24-bit-specific defect remains; what is left is the shared preset-ladder
deficit (filter order capped at index 1 = order 8, frame `lpc_mode` always 0).

**Status.** Measured, not applied: the ceiling raise touches six call sites and
needs the full matrix before it can ship, so the encoder tree is unchanged by
this experiment (verified: re-encoding after the revert reproduces 180 121 B,
and `tests/takdecomp_matrix.sh` reports `failures: 0` on the reverted tree).

---

## E006 - Subframe segmentation: bounded grid search (implemented)

**Hypothesis** (open question 1a). The encoder tried only 1, 2 and 4
subframes, at the fixed half and quarter points, while the format allows 1-8
subframes at any 6-bit grid position (a multiple of `subframe_scale`). Placing
boundaries where the signal changes should recover part of the ~20% gap.

**Change.** `src/tak_compat/tak_encoder_subframe.cpp` (then `takdecomp/src/core/tak_encoder_subframe.cpp`):

- `plan_subframe_splits` is a dynamic program over boundary indices
  `0..min(63, (size-1)/subframe_scale)`: 1-8 subframes, 6 bits per split point,
  7 + 56 bits per block. Its interval costs are *exact* for the no-filter path
  (the real entropy bit count per window per mode, prefix-summed once per
  channel), so the whole grid costs about 34 passes over the block - roughly 5%
  of one `evaluate_subframe` call. The constant 56 approximates the warmup block
  and descriptors a filtered subframe pays; it was tuned (see the table) and the
  result is flat between 56 and 160.
- Candidate partitions are now **priced by writing them** into a scratch
  `BitStreamWriter` and taking its bit count, not by the cost estimate. A new
  candidate can therefore never make a file larger than the configuration it
  replaces - a modelled win was measured to *add* 270 bytes before this, because
  `SubframeChoice::total_bits` still uses the single-mode residue estimate (the
  E003 limitation). `evaluate_subframe` results are cached per (offset, length)
  and shared by all candidates.
- Candidates: the uniform ladders 2/4/8 (a superset of the old fixed points) and
  the grid search's non-uniform proposal.

**Method.** Encode the seven fixtures at `-p0`, `-p2`, `-p4`; decode every
stream with this decoder and with `Takc.exe` and compare against the source;
run `tests/takdecomp_matrix.sh` and the vendored `test_encoder_matrix.py`.
Timing is wall clock, three alternating runs per file, against the same code
restricted to the old 2/4 candidate set.

**Result: totals (bytes).**

| variant | p0 | p2 | p4 |
| --- | ---: | ---: | ---: |
| no splits at all (`test_subframe_splits=false`) | 776 769 | 715 205 | 682 287 |
| old fixed 2/4 points (baseline) | 772 534 | 697 016 | 673 210 |
| grid search only, model penalty 56 | 772 534 | 696 775 | 672 409 |
| grid search only, model penalty 0 | - | 696 919 | 672 633 |
| grid search only, model penalty 96 / 160 | - | 696 775 | 672 409 |
| uniform ladder 2..8, exact-priced (probe, not shipped) | 764 485 | 692 617 | 671 003 |
| **shipped: ladder 2/4/8 + grid search** | **765 304** | **692 734** | **671 137** |
| ladder 2/3/4/6/8 + grid search | 764 847 | 692 664 | 671 057 |

So: -0.94% at `-p0`, -0.61% at `-p2`, -0.31% at `-p4` against the previous
encoder; aggregate `-p2` goes from 21.1% larger than the reference to 20.4%.

**Result: per fixture at `-p2`.**

| fixture | before | after | official TAK |
| --- | ---: | ---: | ---: |
| loud_st | 31 685 | **29 133 (-8.1%)** | 37 295 |
| my_s16_44_6ch | 99 648 | 99 642 | 84 818 |
| my_s16_44_mono | 71 750 | 71 693 | 60 005 |
| my_s16_44_st | 274 373 | 274 196 | 228 897 |
| my_s16_8k_mono | 17 550 | 17 550 | 17 399 |
| my_s24_44_st | 180 121 | **178 807 (-0.7%)** | 127 367 |
| quiet_st | 21 889 | **21 713 (-0.8%)** | 19 800 |

The gain concentrates where the material is non-stationary (loud_st, quiet_st)
or wide (24-bit); stationary synthetic tones do not move. No fixture grew.

**Result: encoder time (`my_s16_44_st` 88 200 samples / `my_s16_44_6ch`).**

| preset | stereo before | stereo after | 6ch before | 6ch after |
| --- | ---: | ---: | ---: | ---: |
| p0 | 1 449 ms | 1 667 ms (+15%) | 152 ms | 211 ms (+39%) |
| p2 | 1 759 ms | 1 890 ms (+7%) | 225 ms | 265 ms (+18%) |
| p4 | 2 465 ms | 2 864 ms (+16%) | 496 ms | 565 ms (+14%) |

Bounded as designed: the extra work is one ladder rung (an eighth-sized
analysis volume) plus the grid proposal, never more than ~+40% here. Decode
time is untouched.

**Result: what actually did the work.** Trace of the shipped encoder shows the
new streams use 8, 7, 6, 5, 3 and 1 subframes where the old encoder always used
4. But the grid search's own proposal contributes only -144 B at `-p2` and
-414 B at `-p4` on top of the ladder (692 878 vs 692 734, 671 551 vs 671 137);
the ladder supplies the rest. The reason is visible in the model: it prices a
block with the no-filter entropy cost, which cannot see the filter gain that
makes short subframes pay, so it wants 1-4 subframes where exact pricing wants
5-8. A plain exact-priced 2..8 ladder beats the model's own proposals
(692 617 vs 696 775) and is within 0.02% of the shipped set while costing a
third more time.

**Conclusion.** Segmentation is worth 3.1% at `-p2` (715 205 -> 692 734) and
1.6% at `-p4`, not the ~20% open question 1a expected, and the old fixed points
already captured 81% of it at `-p2`. Open question 1a is therefore answered:
subframe placement is a minor term. The remaining ~20% is not in segmentation.

**Correctness.** `tests/takdecomp_matrix.sh`: `failures: 0` (reference
cross-check, integrity, `-v`, `-ihs`, encoder validation). Vendored
`test_encoder_matrix.py` on the changed encoder: **810/810 passed** (8/16/24-bit,
1, 2, and 6 channels, 44.1-192 kHz, p0/p2/p4, every stream decoded by both decoders).

**Limitations.** Seven short synthetic fixtures; the ladder is 2/4/8 by choice,
so 3/5/6/7 are only reachable through the grid proposal, which the model
under-values. The per-interval cost model is not filter-aware; making
`evaluate_subframe`'s own accounting plan-aware (the E003 open item) is the
prerequisite for a grid search that could replace the ladder.

---

## E007 - Audit remediation: correctness, undefined behaviour and CLI

A line-by-line audit of the 29 sources reported 34 findings. Each was checked
against the code before anything changed; the ones that proved real are fixed
here, and the few that did not hold were left alone (listed at the end).

**Lossless-integrity fixes (encoder).**
- Stereo frames shorter than 16 samples are written as plain PCM, but the
  channels were decorrelated first and the decoder never inverts that, so a
  final frame of 1..15 samples was decoded corrupted. Decorrelation is now
  skipped for those frames.
- Cross-channel FIR decorrelation (modes 6/7) was a candidate for any frame
  longer than the filter, but the decoder and the TAK format require at least
  257 samples there. A final frame of 16..256 samples could therefore produce
  an undecodable stream. The modes are now evaluated only at `len >= 257`: a
  100-sample final frame falls back to mode 3 while full frames still select
  mode 7 (verified with `TAK_TRACE`).
- The entropy coder could emit a scale wider than 29 bits (which the decoder
  rejects) and could wrap `x + escape` for extreme residuals; both are now
  refused instead of writing a stream that cannot be read.
- Under `-ihs`, a trailing partial sample wrote a phantom 16384-sample frame;
  input ending mid-sample is now an error. An input with no complete sample
  frame is refused too (it used to underflow the last-frame offset).
- `transition_bits` understated `+1` and `+-2..+-4` mode changes by one bit,
  which biased the residue-mode DP.
- The residue-mode ceiling was hard-wired at 34 although the format has 50.
  Raising it is the E005 fix, now applied: **p0 765 304 -> 698 008, p2
  692 734 -> 654 929, p4 671 137 -> 647 966 bytes**. At `-p2` the 24-bit
  fixture alone accounts for it (178 807 -> 141 006, -21.1%); the 16-bit
  fixtures move by one byte or not at all. Encode time, three runs at `-p2`:
  stereo 1 908-2 024 ms (was 1 890 ms), 6-channel 286-292 ms (was 265 ms).
  Decode time is unchanged.

**Decoder.**
- Multichannel decoding iterated `channels_` entries instead of the coded
  entry count `chan`. With pairwise (index 1) decorrelation `chan` is smaller,
  so stale entries were decoded again and the bitstream desynchronised. The
  channel map is now also checked for completeness, as FFmpeg does.
- `predictor_sizes[15]` is 0 and was accepted as a filter order.
- The frame's embedded stream info was parsed and discarded, leaving a raw
  stream without a format; `MonoStereo` with more than two channels is now
  rejected; the unconditional `printf` in every frame header is gone.
- `decode_segment` used signed 32-bit arithmetic for the zigzag value, which
  overflows (UB) and makes the final shift arithmetic; it is unsigned now, as
  in FFmpeg.
- Signed-overflow UB in the filter and FIR accumulators, `tfilter`, the sample
  shift, `get_sbits` and `skip_bits` became defined 32-bit arithmetic that
  produces the same bits.
- Trace counters are `thread_local`, so concurrent decoders no longer race.

**WAV, tags, MD5, CLI.**
- An odd-sized `fmt ` chunk consumed the first byte of the next chunk header,
  desynchronising the parser; the pad byte is now read exactly once.
  `WAVE_FORMAT_EXTENSIBLE` is accepted only for the PCM subformat, and every
  header read is checked (no uninitialised stack bytes, no missing `data`).
- `-ihs` no longer stores the untrustworthy source header (the decoder
  synthesises an accurate one), writes 0 in the frame header's sample count,
  and `-v` compares whole sample frames instead of also demanding trailing
  bytes.
- APEv2 reading rejects a missing key terminator and checks every read and
  length subtraction (the old `pos + item_len` test could wrap).
- MD5 initialises its buffer and digest, counts bits in 64 bits, and no longer
  calls `memcpy` from a null pointer.
- `-q`/`-silent` is silent now (it was not passed to the decoder and `-v`
  printed anyway); unknown `-options` and extra arguments are errors instead
  of being taken for file names; `-e` with `-d`/`-t` is rejected; `-w` no
  longer needs two Enters; the version string is consistent.
- Decoding advances by the exact byte count `decode_frame` reports and stops
  at the last frame, replacing the quadratic sync scan that could also
  truncate a frame whose payload contained `0xA0FF`.

**Verification.** `tests/takdecomp_matrix.sh`: `failures: 0` (reference
cross-check, integrity, `-v`, `-ihs`, zero-sample input). Vendored
`test_encoder_matrix.py`: **810/810 passed** (every stream decoded by both
codecs). `test_decoder_matrix`, `test_loud_stereo`,
`test_decorrelation_fixtures` and `test_roundtrip` pass as well. New
short-final-frame check: six fixtures (8/16/24-bit, mono/stereo, final frames
of 7/10/16/100/256 samples) at p0/p2/p4 decode byte-identically with both
decoders.

**Findings that did not hold.** The claimed `dshift > 16` truncation cannot
occur: `try_filter_encode` shifts the peak down until it fits 16 bits, so
`dshift` is at most 16 (the reachable part was `std::abs(INT32_MIN)`, now
avoided and defended against). `saturate_int16` differing from FFmpeg is
deliberate: takc.exe is the reference and it saturates. The modes 6/7 tail
handling mirrors the decoder and 810/810 byte-identical round trips confirm
it. The rest of the audit held as described.

**Not applied at E007 (historical snapshot).** At E007, `-fsl#` was parsed and
ignored, `-fi#` mode digits were accepted and ignored, `-p#m`/`-p#e` variants
were rejected *(since implemented; see E010 and Current Status)*,
`get_position_bytes()` returned `int`, WAV/PCM output was host-endian only with
no explicit >4 GiB RIFF guard, `do_file_info` read the whole file, progress
speed assumed 44.1 kHz, and the 35-bit last-frame sample counter and 21-bit
frame number wrapped on very long streams.

---

## E008 — Search `dshift` instead of deriving it from the sample peak

**Hypothesis.** A decoder-trace bit budget of `my_s16_44_st.wav` put 107% of the remaining `-p2` gap in the filter residuals: 14.2 bits per
residual sample here against 11.9 for the reference. Order, coefficient
precision, frame-LPC differencing and frame size had all been excluded by
measurement, which left one structural difference untested: `dshift` was
derived from the sample peak (0 for 16-bit material, 1 for 24-bit), while the
reference codes 1..4.

**Why it can pay.** `dshift` scales the predictor's output: the filter sum is
clipped to 13 bits and shifted back left by `dshift`, so at 0 a prediction can
never exceed ±8191 however loud the signal is, at 2 it reaches ±32764 and at 3
±65528. Against that, every step truncates the history the filter feeds back
and costs 4 header bits when nonzero. Neither direction dominates and the
optimum is content dependent, so it cannot be derived - only searched.

**Change.** `try_filter_encode` (`src/tak_compat/tak_encoder_filter.cpp`, then `takdecomp/src/core/tak_encoder_filter.cpp`)
prices every `dshift` from the range minimum - the smallest shift that keeps a
sample inside int16, where the decoder stores the filter history - through
`min + 4`, capped at the format's 15+1. The predictors are re-derived per
candidate because the truncation changes the signal the autocorrelation sees.
The cheapest block wins, so the previous choice (the minimum) is still in the
candidate set and a candidate can never make a subframe larger. The
`dshift`-independent warmup price is now computed once per call instead of once
per candidate, and the same hoisting speeds up the `-pMax` coordinate descent.

**Result (bytes, `-p2`, `tests/fixtures/wavs`).**

| fixture | before | after | delta | official TAK -p2 | vs official |
| --- | ---: | ---: | ---: | ---: | ---: |
| loud_st | 29 133 | 29 133 | 0 | 37 295 | -21.9% |
| my_s16_44_6ch | 99 641 | 94 396 | -5.3% | 84 818 | +11.3% |
| my_s16_44_mono | 71 692 | 65 980 | -8.0% | 60 005 | +9.9% |
| my_s16_44_st | 274 195 | 255 292 | -6.9% | 228 897 | +11.5% |
| my_s16_8k_mono | 17 549 | 17 549 | 0 | 17 399 | +0.9% |
| my_s24_44_st | 141 006 | 134 691 | -4.5% | 127 367 | +5.7% |
| quiet_st | 21 713 | 21 713 | 0 | 19 800 | +9.7% |
| **total** | **654 929** | **618 754** | **-5.5%** | 585 581 | +5.7% |

The six 16-bit fixtures alone go from +14.7% to +8.0% of the reference
(513 923 -> 484 063 vs 448 214). Other presets move too: `-p0`
698 008 -> 697 881 and `-p4` 647 966 -> 573 394 (-11.5%, the `-p4` ladder tries
more orders so more subframes reach a shift that helps them). The fixture that
barely moves (8 kHz mono, `loud_st`) is the one the reference also barely beats.

**Bit budget after the change (`my_s16_44_st.wav`, `-p2`, decoder trace).**
Channel bits 2 191 540 -> 2 040 322 against 1 828 249 for the reference;
filter residuals 2 186 707 -> 2 016 454 against 1 796 324, so the residual gap
fell from 390 383 to 220 130 bits (-43.6%). `dshift` histogram (subframes):
`{0:14, 1:2, 2:49, 3:26, 4:34, 5:3}`; the reference codes
`{0:8, 1:2, 2:11, 3:47, 4:28}`. The search does not merely copy the reference:
it picks 0 where the reference picks 2 and 5 where the reference never goes.

**Cost (encode time, this host).** `my_s16_44_st.wav` `-p2`: 1 888 -> 2 505 ms
(+33%); `my_s16_44_6ch.wav` `-p2`: 273 -> 485 ms (+78%); the reference does the
stereo file in 47 ms. Five candidates instead of one is a 5x cost on the filter
search itself; it shows up as +33% end to end because the subframe-split search
and the unfiltered pricing stay unchanged. Three of 128 stereo subframes chose
the top of the searched range, so `min + 4` is just wide enough to be worth
watching but was not extended: the extra candidate costs as much as any other.

**Verification.** `tests/run_all.sh`: `matrix`, `wavs`,
`test_decorrelation_fixtures`, `test_loud_stereo`, `test_decoder_matrix`,
`test_encoder_matrix` (810/810) and `test_roundtrip` all pass; the stereo file
decodes byte-identically.

**Conclusion.** Almost half the residual gap was a derived parameter that should
have been searched. The residuals still carry all of the remaining gap
(220 130 of the 212 073-bit total), and the reference still differs in order
(max 32 vs 8 here), `size` (7 vs 6) and per-channel `lpc_mode` (1 vs 0), so the
next lever is the filter ladder, not the shift.

---

## E009 — FLAC-Class Decoder Performance (TAK 2.3.3 & TAK-X v2.1)

**Hypothesis.** Both the TAK 2.3.3 compatibility decoder and TAK-X v2 decoder trailed FLAC `-8` decoding throughput due to scalar/1-sample-at-a-time IIR LPC loops, single-threaded TAK 2.3.3 frame decoding, 8-bit rANS renormalization in Mode 4, scalar cross-channel FIR decorrelation, and runtime-dispatched Huber-NLMS loops.

**Changes.**
- **TAK 2.3.3 Decoder (`include/tak_decoder/simd_dot.hpp`, `include/tak_decoder/decoder.hpp`, `src/tak_compat/tak_decoder_decorrelate.cpp`, `src/cli/takc.cpp`)**: Block-8 Triangular Lookahead AVX2 LPC, 4-sample AVX2 decorrelation FIR, 3-instruction AVX2 stereo/mono PCM packing, 512 KiB I/O buffering, and persistent-pool multi-threaded parallel frame decoding.
- **TAK-X v2.1 Decoder (`include/takx/takx_rans.hpp`, `include/takx/takx_rans_tables.hpp`, `src/takx/takx_predictor.cpp`, `src/takx/takx_codec.cpp`)**:
  - Added **Mode 5 `FastRans16`** (16-bit single-instruction renorm, Mag+Sign branchless sign decode, 8 KiB L1-resident LUTs over 8 GGD shapes $\times$ 24 1/8-octave scales, segment-hoisted `mod_mode=1/2` modulation).
  - Block-8 Triangular Lookahead AVX2 LPC with Q15 `i16` overflow-split (`n_ovf <= 16`) so Q15 lag-1 taps $> 32767$ stay on the fast `i16` AVX2 path; compile-time templated in-place AVX2 Cascaded Huber-NLMS (`T in {16..512}`, `B in {1, 4, 8}`, block-shared normalization, register-only `hsum4_madd_i64_regs_avx2`); AVX2 `i16`/`i32` cross-channel decorrelation FIR; vectorized PCM packing and 512 KiB I/O buffers.

**Result (earlier pre-release measurement session — superseded by [README.md](../README.md#benchmarks)).**
The table below records the initial ad-hoc timing session on the 180.0 s 16-bit/44.1 kHz stereo WAV (`i5-1135G7`, 4c/8t AVX2, Clang 23 Release, median of 3 runs) before `tools/benchmark.py` was standardized. The canonical, reproducible `v2.1.0` measurements run under `tools/benchmark.py` on the same host are in [README.md Table 1](../README.md#1-studio-music-corpus-8-tracks-22842000-b-pcm--180-s-wav-decode-31752000-b-pcm) (where `FLAC -8 (FFmpeg)` measured `482.7x` / `1,398.2x` RT, TAK 2.3.3 `-p2` `511.6x` / `1,352.1x` RT, TAK 2.3.3 `-p4m` `338.1x` / `987.5x` RT, TAK-X v2.1 `-p0` `270.3x` / `1,025.0x` RT, `-p1` `175.1x` / `768.3x` RT, and `-p2` `104.8x` / `505.1x` RT).

| Codec | 1-Thread Decode (E009 session) | Auto Parallel Decode (E009 session) |
| --- | ---: | ---: |
| FLAC `-8` (FFmpeg) | `305.0 ms` (`590.2x` RT) | `125.7 ms` (`1,431.6x` RT) |
| Our TAK 2.3.3 `-p2` | `382.8 ms` (`470.2x` RT) | **`137.1 ms` (`1,313.1x` RT)** |
| Our TAK 2.3.3 `-p4m` | `389.6 ms` (`462.0x` RT) | **`150.1 ms` (`1,198.9x` RT)** |
| Our TAK-X v2.1 `-p0` | `473.9 ms` (`379.8x` RT) | **`144.6 ms` (`1,244.5x` RT)** |
| Our TAK-X v2.1 `-p1` | `959.5 ms` (`187.6x` RT) | **`257.8 ms` (`698.2x` RT)** |
| Our TAK-X v2.1 `-p2` | `1,472.1 ms` (`122.3x` RT) | **`336.2 ms` (`535.3x` RT)** |
| Reference TAK 2.3.3 `-p4m` (`Takc.exe`) | `518.0 ms` (`347.5x` RT) | N/A |
| WavPack `-hh` (FFmpeg) | `1,668.8 ms` (`107.9x` RT) | `693.7 ms` (`259.5x` RT) |

**Conclusion.** Across both the initial E009 timing pass and the standardized `v2.1.0` `tools/benchmark.py` run in `README.md`, multi-threaded TAK 2.3.3 `-p2` (`1,352x` RT in `README.md`) closely tracks `FLAC -8 (FFmpeg)` (`1,398x` RT), TAK-X v2.1 `-p0` (`1,025x` RT) and TAK 2.3.3 `-p4m` (`988x` RT) decode near `1,000x` RT, and TAK-X v2.1 `-p1`/`-p2` (`505x–768x` RT) decode faster than both `WavPack -hh (FFmpeg)` (`368x` RT) and single-threaded Reference `Takc.exe` (`361x` RT). AVX2 and scalar decode paths are verified bit-exact across the test suites under `tests/` and in CI (including non-AVX2 x86/ARM64 targets).

---

## E010 — TAK-X v2.1 & TAK 2.3.3 Substantial Compression Gains

**Changes.**
- **TAK-X v2.1 (`src/takx/takx_predictor.cpp`, `src/takx/takx_codec.cpp`, `include/takx/takx_rans.hpp`)**: Exact causal Covariance Cholesky IRLS-L1 estimator with Q15 PARCOR & Direct Q15 LPC (`sf_flags` bits 5–6), hard-clipping `RangeClamp` (`nlms_hdr` bit 3), Cascaded Block-Tiled Division-Free Q15 Huber-NLMS (`0..4` stages, `16..512` temporal + `32/64` cross-channel taps), up to 31-tap pre-whitened stereo FIR, up to 16 DP subframes, Mode 5 `FastRans16` with `{16, 32, 64, 128}` partitions, and extended adaptive frame sizes (`8192..49152`). Backwards-compatible with all `TKX2` v2 streams.
- **TAK 2.3.3 Compatibility (`src/tak_compat/tak_encoder_decorrelate.cpp`, `src/tak_compat/tak_encoder_filter.cpp`)**: Added order-8 LPC-prewhitened cross-channel FIR & scale factor candidates (modes 4–7) and exact causal Covariance Cholesky IRLS-L1 -> Levinson step-down PARCOR. 100% bitstream-compatible with Reference `Takc.exe` and `FFmpeg`.

**Result (8-track real-music studio corpus, 16-bit/44.1 kHz & 24-bit/48 kHz, `22,842,000` B PCM).**

| Codec | Total Bytes | Ratio | vs Ref TAK `-p4m` | vs FLAC `-8` |
| --- | ---: | ---: | ---: | ---: |
| **TAK-X v2.1 `-p4m`** | **`13,571,690`** | **`59.416%`** | **`-1.139 pp`** | **`-3.151 pp`** |
| **TAK-X v2.1 `-p3`** | `13,612,622` | `59.595%` | `-0.960 pp` | `-2.972 pp` |
| **TAK-X v2.1 `-p2`** | `13,659,889` | `59.802%` | `-0.753 pp` | `-2.765 pp` |
| **Our TAK 2.3.3 `-p4m`** | `13,695,803` | `59.959%` | `-0.596 pp` | `-2.608 pp` |
| **Our TAK 2.3.3 `-p2`** | `13,783,297` | `60.342%` | `-0.213 pp` | `-2.225 pp` |
| **TAK-X v2.1 `-p1`** | `13,794,896` | `60.393%` | `-0.162 pp` | `-2.174 pp` |
| Reference TAK 2.3.3 `-p4m` | `13,831,908` | `60.555%` | `0.000 pp` | `-2.012 pp` |
| Reference TAK 2.3.3 `-p2` | `13,976,432` | `61.187%` | `+0.632 pp` | `-1.380 pp` |
| WavPack `-hh` | `14,019,608` | `61.376%` | `+0.821 pp` | `-1.191 pp` |
| FLAC `-8` | `14,291,607` | `62.567%` | `+2.012 pp` | `0.000 pp` |

**Verification.** `sh tests/run_all.sh` (9/9 suites, including Reference `Takc.exe` encoder/decoder cross-check matrices), `ctest` (all registered local suites), and `tests/test_sanitizers.py` under ASan+UBSan (`26/26` pass, `0` sanitizer hits across `189` hostile mutated/truncated streams) all passed with zero compiler warnings.

---

## Current Status & Open Questions (Post-E010)

Items raised in earlier experiments (E001–E008) that have since been resolved:
- **Compression gap vs Reference `Takc.exe` (resolved in E010):** TAK 2.3.3 compatibility mode now beats Reference `Takc.exe` on the 8-track studio corpus at both `-p2` (`60.34%` vs `61.19%`) and `-p4m` (`59.96%` vs `60.56%`), and TAK-X v2.1 `-p4m` reaches `59.42%` (`-1.14 pp` below Reference TAK `-p4m`, `-3.15 pp` below `FLAC -8 (FFmpeg)`).
- **Preset evaluation suffixes (resolved):** `-p#e` and `-p#m` (as well as `-pMax` and `-p5`) are now parsed and implemented in both TAK 2.3.3 and TAK-X modes.
- **Studio-music corpus & reproducibility (resolved):** E009/E010 evaluated an 8-track 16-bit/44.1 kHz & 24-bit/48 kHz studio corpus plus a 180 s decode track; `tools/benchmark.py` reproduces the studio tables on any local WAV directory and provides deterministic synthetic and `--extended` benchmarks for any reader.

Remaining open questions:
1. **High-preset encode throughput.** While `-p0` encodes at `115.9x` RT (TAK-X v2.1) and `-p1` at `9.5x` RT, maximum-compression presets (`-p3` at `0.8x` RT, `-p4m` at `0.2x` RT on the 8-track studio corpus) remain far slower than Reference `Takc.exe` (`60.9x` RT at `-p4m`) because of exhaustive IRLS-L1, multi-stage Huber-NLMS, and DP candidate search. Pruning low-value search candidates without sacrificing compression ratio is still open.
2. **ARM64 NEON coverage.** NEON currently accelerates only 4 kernels in `include/tak_decoder/simd_dot.hpp` (`dot_i16_neon`, `autocorr_range_d_neon`, `burg_dot_d_neon`, `burg_update_d_neon`). `src/takx/takx_predictor.cpp` has no dedicated NEON kernels, and ARM64 LPC reconstruction, decorrelation FIR, Huber-NLMS, and PCM packing run scalar C++20.
3. **Standalone MIT library packaging.** `takx_core` and `tak_io` sources are MIT-licensed, but their current CMake targets link `takenc_core` and include LGPL-2.1-or-later helpers (`simd_dot.hpp`, `md5.hpp`, `psycho.hpp`, `worker_pool.hpp`). Decoupling those helpers if standalone MIT static libraries are desired remains open.
4. **Public-domain music benchmark corpus.** The studio corpus tracks are commercial recordings and cannot be redistributed in the repository; adding an optional public-domain / Creative Commons music benchmark manifest alongside the synthetic `tests/generate_test_wavs.py` and `--extended` tables would expand independent real-music reproducibility.
