# TAK-X v2 / v2.1 Bitstream & Architecture Specification

**TAK-X** (`.takx`, magic `"TKX2"`, optional hybrid lossless correction sidecar `.takxc`, magic `"TKXC"`) is an unconstrained next-generation lossless and psychoacoustic hybrid audio codec designed for state-of-the-art compression efficiency alongside FLAC-class parallel decoding throughput. The **v2.1** extensions use reserved header bits inside the `TKX2` container, maintaining 100% backwards-compatible decoding of existing `TKX2` streams.

## 1. Stream Capabilities

| Parameter | Range / Support |
| :--- | :--- |
| Integer PCM | `8`, `16`, `24`, `32`-bit signed/unsigned PCM (bit-exact lossless) |
| Floating-Point PCM | `32`-bit IEEE-754 float (`Float32`) & `64`-bit IEEE-754 double (`Float64`), preserving `-0.0`, subnormals, `±Inf`, arbitrary NaN payloads, and `>0 dBFS` peaks bit-identically |
| Channels | `1` to `32` channels |
| Sample Rates | `1 Hz` to `768,000 Hz` |
| Archival Containers | RIFF WAVE and EBU RF64 (`>4 GiB`) whole-file head/tail chunk archival |
| Integrity | Per-chunk IEEE CRC-32 + canonical stream PCM MD5 |
| Random Access | Built-in delta-packed 64-bit `SeekTable` (6 bytes per frame entry, O(1) sample-accurate seek) |
| Metadata | Native CRC-32 `TagMeta` UTF-8 key-value chunk |
| Hybrid Mode | Psychoacoustic lossy core (`.takx`, `-lossy0..5`) + modular lossless restoration sidecar (`.takxc`, `-c`) with synchronized O(1) seek |

## 2. Container Layout (`TKX2`)

Every `.takx` stream consists of a fixed 34-byte header, a sequence of CRC-32-protected typed chunks, and a fixed 49-byte footer:

```text
+-------------------------------------------------------------------+
| StreamHeader (34 bytes):                                          |
|   [0..3]   Magic: "TKX2"                                          |
|   [4]      Version = 2                                            |
|   [5]      Flags (0x01=HasWaveMeta, 0x02=HasSeekTable,            |
|                   0x04=HasMd5, 0x08=ExactFile,                    |
|                   0x10=HasTags, 0x20=Lossy, 0xC0=reserved 0)      |
|   [6]      SampleFormat (0=Int8, 1=Int16, 2=Int24, 3=Int32,       |
|                          4=Float32, 5=Float64)                    |
|   [7]      BitsPerSample (8, 16, 24, 32, 64)                      |
|   [8..11]  SampleRate (uint32 LE)                                 |
|   [12..13] Channels (uint16 LE)                                   |
|   [14..17] ChannelMask (uint32 LE)                                |
|   [18..25] TotalSamples (uint64 LE; patched at end if seekable)   |
|   [26]     LossyQuality (0..5 when Lossy flag set, else 0)        |
|   [27..29] Reserved (0)                                           |
|   [30..33] HeaderCRC32 (IEEE 802.3 CRC-32 over bytes 0..29)       |
+-------------------------------------------------------------------+
| Chunks (repeated):                                                |
|   [0]      ChunkType:                                             |
|              0x01 = WaveMeta   (RIFF/RF64 head & tail archival)   |
|              0x02 = SeekTable  (6-byte delta-packed 64-bit index) |
|              0x03 = TagMeta    (UTF-8 key=value metadata map)     |
|              0x10 = AudioFrame (independently decodable frame)    |
|              0x11 = CorrFrame  (hybrid .takxc residual frame)     |
|              0xFF = StreamFooter (49 bytes, terminates stream)    |
|   [1..8]   PayloadLength (uint64 LE)                              |
|   [9..]    Payload bytes                                          |
|   [end-4]  ChunkCRC32 (over ChunkType + PayloadLength + Payload)  |
+-------------------------------------------------------------------+
| StreamFooter (49 bytes):                                          |
|   [0]      0xFF                                                   |
|   [1..8]   TotalSamples (uint64 LE)                               |
|   [9..16]  TotalFrames (uint64 LE)                                |
|   [17..24] SeekTableOffset (uint64 LE)                            |
|   [25..40] PCM MD5 digest (16 bytes)                              |
|   [41..44] FooterCRC32 (over bytes 0..40)                         |
|   [45..48] FooterMagic: "2XKT"                                    |
+-------------------------------------------------------------------+
```

## 3. DSP Prediction & Decorrelation Pipeline

Each `AudioFrame` is self-contained (enabling deterministic multi-threaded `WorkerPool` encoding and parallel decoding):

1. **Bit-Exact Float32 & Float64 Representation**:
   - Floating-point frames determine an optimal binary exponent scale to extract a smooth integer core channel while isolating non-integer mantissa tails, subnormals, `-0.0`, `±Inf`, and NaN bit payloads into compact rANS-coded exact residual streams.
2. **Pre-Decorrelation Frame Differencing (`0..2`) & Multichannel Decorrelation**:
   - **Stereo (`2 ch`)**: RD-selected across 8 modes — Independent, Mid-Side, Left-Side, Right-Side, pre-whitened IRLS-L1 Q13 Cross-Channel FIR (`L -> R` and `R -> L`, up to **31 taps** in `{0, 1, 3, 5, 9, 15, 23, 31}`), 3-step integer Givens/FIR lifting, and piecewise time-varying sub-block M-S + FIR, accelerated by bit-exact AVX2 `i16`/`i32` FIR kernels.
   - **Multichannel (`3..32 ch`)**: Maximum-correlation spanning forest with quantized integer cross-channel prediction weights.
3. **Multi-Scale DP Variable-Boundary Subframes (up to 16 Subframes)**:
   - Subframes (`1..16` per channel) use dynamic-programming split optimization with zero-warmup causal lookback across subframe boundaries.
4. **Cascaded Residual Predictor Stack**:
   - **Stage 1 — Q12/Q15 Companded PARCOR & Direct Q15 Dense LPC (`sf_flags` bits 5 & 6)**: Up to 252 taps fitted via Levinson, Burg, Closed-Loop Quantized Burg, and exact causal Covariance Cholesky IRLS-L1. Encoded either via 4-tier non-uniform companded PARCOR (`qbits=12` or `15`) or direct Q15 taps (`sf_flags` bit 6), with RD group-width squeezing, coordinate-descent polish, 1-LSB-interpolated `dshift` de-dithering, optional hard-clipping `RangeClamp` (`nlms_hdr` bit 3), and bit-exact AVX2 Block-8 Triangular Lookahead `i16` overflow-split IIR reconstruction.
   - **Stage 2 — Fractional-Delay Long-Range Pitch Predictor (LTP)**: 3-tap fractional-delay comb filter targeting harmonic/vocal periodicity.
   - **Stage 3 — Greedy OMP Sparse LPC**: Orthogonal Matching Pursuit selecting long-lag taps beyond the dense LPC horizon.
   - **Stage 4 — Cascaded Block-Tiled Division-Free Q15 Huber-NLMS (`nlms_hdr` bit 7 -> 0..4 stages)**:
     - Supports `16, 32, 64, 128, 256, 512` temporal taps plus `32, 64` non-causal cross-channel taps, block sizes `B = 1` (single-YMM-register zero-lag 16-tap), `B = 4`, and `B = 8`, bidirectional scaling `shift_s in [-8..+24]`, adaptive Huber outlier clipping, optional leakage (`w -= w >> 10`), O(1) sliding energy, and chunked 64-tap `int64_t` widening so in-place AVX2 and scalar C++ produce 100% bit-identical output on every platform. Legacy `nlms_hdr` bit 7 = `0` retains 100% compatibility with v2 64-tap NLMS streams.
5. **Entropy Coding (`Mode 5 FastRans16` & `Mode 4 ParametricGgdRans`)**:
   - **Mode 5 (`FastRans16`)**: 4-way interleaved 32-bit rANS with single-instruction 16-bit renormalization, branchless Mag+Sign decoding, 8 KiB L1-resident slot tables spanning 8 GGD shapes ($\beta \in [0.65, 2.35]$) $\times$ 24 1/8-octave scales (`M = 2048`), Viterbi-DP partition lengths `{16, 32, 64, 128}`, and segment-hoisted causal/cross-channel volatility modulation.
   - **Mode 4 (`ParametricGgdRans`)** and empirical 1-context rANS / Golomb-Rice remain fully supported for backwards compatibility and sparse/exception streams.

## 4. Hybrid Lossless Correction Sidecar (`TKXC`)

When encoded with `-x -lossy<0..5> -c`, `takc` emits:
- A standalone playable psychoacoustic lossy `.takx` core (decodable on its own with `-noc`), and
- An aligned `.takxc` (`"TKXC"`) correction stream containing CRC-32-protected modular residual frames and a mirrored delta-packed `SeekTable`, enabling bit-exact whole-file WAV/RF64 restoration (including Float32/Float64 NaN/Inf/`-0.0`) and synchronized O(1) `--seek` across the hybrid pair.
