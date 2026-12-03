# TAK-X v2 Bitstream & Architecture Specification

**TAK-X v2** (`.takx`, magic `"TKX2"`, optional hybrid lossless correction sidecar `.takxc`, magic `"TKXC"`) is an unconstrained next-generation lossless and psychoacoustic hybrid audio codec designed for maximum compression efficiency alongside high-throughput parallel decoding.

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
|   [5]      SampleFormat (0=Int8, 1=Int16, 2=Int24, 3=Int32,       |
|                          4=Float32, 5=Float64)                    |
|   [6]      BitsPerSample (8, 16, 24, 32, 64)                      |
|   [7]      Flags (bit0=MD5, bit1=SeekTable, bit2=WaveMeta,        |
|                   bit3=Lossy, bit4=Tags, bits5..7=LossyQuality)   |
|   [8..11]  SampleRate (uint32 LE)                                 |
|   [12..13] Channels (uint16 LE)                                   |
|   [14..21] TotalSamples (uint64 LE; patched at end if seekable)   |
|   [22..25] ChannelMask (uint32 LE)                                |
|   [26..29] MaxFrameSamples (uint32 LE)                            |
|   [30..33] HeaderCRC32 (IEEE 802.3 CRC-32 over bytes 0..29)       |
+-------------------------------------------------------------------+
| Chunks (repeated):                                                |
|   [0]      ChunkType:                                             |
|              0x01 = WaveMeta  (RIFF/RF64 head & tail preservation)|
|              0x02 = AudioFrame (independently decodable frame)    |
|              0x03 = SeekTable (6-byte delta-packed 64-bit index)  |
|              0x04 = TagMeta   (UTF-8 key=value metadata map)      |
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
   - **Stereo (`2 ch`)**: RD-selected across 8 modes — Independent, Mid-Side, Left-Side, Right-Side, Q13 Cross-Channel FIR (`L -> R` and `R -> L`), 3-step integer Givens/FIR lifting, and piecewise time-varying sub-block M-S + FIR.
   - **Multichannel (`3..32 ch`)**: Maximum-correlation spanning forest with quantized integer cross-channel prediction weights.
3. **Multi-Scale DP Variable-Boundary Subframes**:
   - Subframes use dynamic-programming split optimization with zero-warmup causal lookback across subframe boundaries.
4. **Cascaded Residual Predictor Stack**:
   - **Stage 1 — Companded PARCOR Dense LPC**: Up to 252 taps encoded via 4-tier non-uniform companded PARCOR codes with 3-bit 4-tap group headers, RD group-width squeezing, coordinate-descent polish, 1-LSB-interpolated `dshift` de-dithering, and AVX2 16-bit/32-bit IIR reconstruction.
   - **Stage 2 — Fractional-Delay Long-Range Pitch Predictor (LTP)**: 3-tap fractional-delay comb filter targeting harmonic/vocal periodicity.
   - **Stage 3 — Greedy OMP Sparse LPC**: Orthogonal Matching Pursuit selecting long-lag taps beyond the dense LPC horizon.
   - **Stage 4 — Backward-Adaptive Integer NLMS**: Monotonic exact-byte-gated 64-tap AVX2 `VPMULHRSW` integer Normalized Least Mean Squares filter requiring zero side-information weights.
5. **Entropy Coding (`ParametricGgdRans`)**:
   - 4-way interleaved 32-bit rANS coder backed by compile-time 2D Quarter-Octave Generalized Gaussian Distribution (GGD) probability tables, power-of-two (`32..256`) Viterbi-DP partition segmentation, and causal/cross-channel scale modulation.

## 4. Hybrid Lossless Correction Sidecar (`TKXC`)

When encoded with `-x -lossy<0..5> -c`, `takc` emits:
- A standalone playable psychoacoustic lossy `.takx` core (decodable on its own with `-noc`), and
- An aligned `.takxc` (`"TKXC"`) correction stream containing CRC-32-protected modular residual frames and a mirrored delta-packed `SeekTable`, enabling bit-exact whole-file WAV/RF64 restoration (including Float32/Float64 NaN/Inf/`-0.0`) and synchronized O(1) `--seek` across the hybrid pair.
