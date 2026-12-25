# TAK-X Bitstream Format Specification (TKX2 / v2.1)

**Status:** Normative specification for container version `2` (`"TKX2"`, TAK-X v2 and v2.1 extensions) and hybrid lossless correction sidecar (`"TKXC"`).  
**Normative frequency tables:** [`docs/takx_rans_tables.json`](takx_rans_tables.json) (SHA-256: `3d63d07019470646fd617daf16174aceff499a23698d7b79bb1b2e030c783e03`).  
**Reference implementation:** [`include/takx/takx_codec.hpp`](../include/takx/takx_codec.hpp), [`include/takx/takx_rans_models.hpp`](../include/takx/takx_rans_models.hpp), [`include/takx/takx_rans_tables.hpp`](../include/takx/takx_rans_tables.hpp), [`src/takx/takx_codec.cpp`](../src/takx/takx_codec.cpp), and [`src/takx/takx_*.cpp`](../src/takx/).  
**Independent reference decoder & conformance suite:** [`tests/reference_decoder.py`](../tests/reference_decoder.py), [`tests/conformance/`](../tests/conformance/), and [`tests/test_conformance.py`](../tests/test_conformance.py).

This specification defines the container layout, bitstream syntax, integer and floating-point arithmetic, entropy coding, and error-rejection rules required to implement an independent, bit-exact TAK-X decoder. Conformance against both the C++ decoder and the independent Python reference decoder (`tests/reference_decoder.py`) is checked by the conformance test suite (see `docs/VERIFICATION.md` for recorded runs). Where a frozen table or API behavior has a historical quirk, this document specifies the normative decoder behavior explicitly.

---

## 1. Conventions and Primitive Operations

### 1.1 Byte Order and Integer Arithmetic

- **Byte order:** All multi-byte fields (`u16`, `i16`, `u24`, `u32`, `i32`, `u64`, `i64`) are little-endian (LSB first).
- **Signed integers:** Two's-complement representation.
- **Signed integer division (`/`):** Truncates toward zero (matching C++20 signed `/` semantics: e.g., `(-7) / 2 == -3`, `7 / 2 == 3`).
- **Arithmetic right shift (`>>`):** For signed `x` and `k >= 0`, `x >> k` denotes floor division `floor(x / 2^k)` (two's-complement arithmetic right shift, as defined by C++20).
- **Integer left shift (`<<`):** Performed in unsigned 64-bit modular arithmetic and converted back to signed `i64` only after verifying range bounds.
- **Modular unsigned casts:** `u32(i32(x))` denotes the unsigned 32-bit value `x mod 2^32`; `u64(x)` denotes the unsigned 64-bit value `x mod 2^64`.
- **Safety bound:** `kSampleSafetyLimit = 2^42 = 4,398,046,511,104`. Any intermediate decoded sample satisfying `v > kSampleSafetyLimit` or `v < -kSampleSafetyLimit` (checked without signed overflow; note that `INT64_MIN` MUST be rejected) MUST be rejected.
- **`bit_width(x)`:** For unsigned integer `x > 0`, returns `floor(log2(x)) + 1` (number of bits required to represent `x`); `bit_width(0) = 0`.
- **Bounds arithmetic:** Length and offset checks are specified over unbounded mathematical integers. Implementations on fixed-width `size_t` / `uint64_t` MUST use subtraction or division forms (e.g., `len <= remaining`, `offset <= fsize - 13`) that cannot wrap.

### 1.2 Bitstream Packing (`FastBitReader` / `FastBitWriter`)

Bit-packed payloads (PARCOR/direct LPC groups, Golomb-Rice streams, rANS extra-bit streams, segment-scale trajectories, and IEEE-754 mantissa tails) are packed **LSB-first** into little-endian bytes:

- Bit `0` of byte `0` is read first, followed by bit `1` of byte `0`, ..., bit `7` of byte `0`, then bit `0` of byte `1`, etc.
- `read_bits(n)` for `0 <= n <= 32` consumes the next `n` LSB-first bits as an unsigned integer (`n == 0` returns `0`).
- `read_bits(n)` for `32 < n <= 64` reads `lo = read_bits(32)` then `hi = read_bits(n - 32)` and returns `lo | (hi << 32)`.
- Reading past the end of the bounded byte span MUST fail.
- Trailing padding bits in the final byte of a bit-packed span are zero-filled by the encoder and ignored by the decoder.

### 1.3 Zigzag Coding

Used by Golomb-Rice (Mode 2), `Rans1Ctx` (Mode 3), and `ParametricGgdRans` (Mode 4):

```text
zigzag_encode(r: i64) -> u64 = ((u64(r) << 1) ^ u64(r >> 63))
zigzag_decode(u: u64) -> i64 = i64((u >> 1) ^ (0 - (u & 1)))
```

This maps `0 -> 0, -1 -> 1, +1 -> 2, -2 -> 3, +2 -> 4, ...`.

### 1.4 Checksums and Canonical PCM Digest

- **CRC-32 (`crc32_ieee`):** Standard IEEE 802.3 CRC-32 (reflected polynomial `0xEDB88320`, initial state `0xFFFFFFFF`, final XOR `0xFFFFFFFF`; `"123456789"` yields `0xCBF43926`).
- **Chunk CRC-32 (`crc32_chunk`):** Computed over the concatenation `ChunkType (1 byte) || PayloadLength (8 bytes LE) || Payload (PayloadLength bytes)`.
- **PCM MD5:** Standard RFC 1321 MD5 computed over the canonical interleaved little-endian raw PCM sample bytes in frame order:
  - `Int8`: unsigned offset-128 bytes (`sample + 128`, 1 byte/sample).
  - `Int16`: signed 16-bit LE (`2` bytes/sample).
  - `Int24`: signed 24-bit LE (`3` bytes/sample).
  - `Int32`: signed 32-bit LE (`4` bytes/sample).
  - `Float32`: raw IEEE-754 binary32 LE bit pattern (`4` bytes/sample).
  - `Float64`: raw IEEE-754 binary64 LE bit pattern (`8` bytes/sample).
  - **MD5 verification policy:**
    - When `HasMd5` (`0x04`) is clear in `StreamHeader.Flags`, the encoder writes 16 zero bytes in `StreamFooter.MD5`.
    - During full sequential decode of a `.takx` stream without a sidecar, if `HasMd5` is set, conforming decoders MUST verify `MD5(decoded_pcm) == StreamFooter.MD5` by default (CLI `-d` and `-t` always verify; library callers may opt out only via explicit API configuration).
    - During full sequential decode with a paired `.takxc` sidecar, conforming decoders MUST always compute both `MD5(lossy_pcm)` and `MD5(restored_pcm)` and verify them against `CorrFooter.LossyMD5` and `CorrFooter.OrigMD5`, **regardless of whether `HasMd5` is set in `.takx`**. If `HasMd5` is also set in `.takx`, `MD5(lossy_pcm)` MUST additionally equal `StreamFooter.MD5`.
    - During `--seek` range decode (partial sample range), full-stream PCM MD5 cannot be computed; when a `.takxc` sidecar is attached and seekable and `HasMd5` is set in `.takx`, the decoder MUST reject if `CorrFooter.LossyMD5 != StreamFooter.MD5`.

---

## 2. Main Container Layout (`TKX2`)

A `.takx` file consists of:
1. A fixed 34-byte `StreamHeader`.
2. Zero or more typed chunks (`WaveMeta`, `TagMeta`, `AudioFrame`, `SeekTable`).
3. A fixed 49-byte `StreamFooter` terminating the stream.

**Chunk order, multiplicity, and trailing bytes:**
- **Canonical encoder order:** optional `WaveMeta` (`0x01`), optional `TagMeta` (`0x03`), zero or more `AudioFrame` (`0x10`) chunks in strictly contiguous `start_sample` order, optional `SeekTable` (`0x02`), terminated by `StreamFooter` (`0xFF`).
- **Permitted decoder order & repeats (full sequential vs `--seek`):** `WaveMeta`, `TagMeta`, and `SeekTable` chunks may appear at any chunk boundary before `StreamFooter`. On full sequential decode, every encountered chunk MUST pass size-cap, CRC-32, and payload validation (including a malformed `SeekTable`, which is rejected on full sequential decode). On seekable `--seek` range decode (§2.5), a corrupt or unparseable `SeekTable` falls back cleanly to linear scan, and non-`AudioFrame` chunks skipped during scanning MUST pass chunk-type, size-cap, and CRC-32 checks without requiring payload parsing. Only the last `WaveMeta` chunk preceding the first `AudioFrame` is used for `ExactFile` WAV/RF64 header/trailer reconstruction (any `WaveMeta` appearing after the first `AudioFrame` is still validated on sequential decode, then ignored for output framing). Repeated `TagMeta` chunks merge entries (later values overwrite earlier values for the same key), subject to cumulative limits of `<= 65,536` distinct keys and `<= 64 MiB` total key+value bytes. Repeated `SeekTable` chunks replace the previously parsed seek table.
- **Header flags vs chunk presence:** `HasWaveMeta`, `HasTags`, and `HasSeekTable` in `StreamHeader.Flags` are advisory hints (for example, on non-seekable outputs where the encoder cannot seek back to clear `HasSeekTable`, `StreamFooter.SeekTableOffset == 0` is authoritative). Decoders process chunks actually present in the stream; `ExactFile` (`0x08`) gates `WaveMeta` header/trailer reconstruction, `HasMd5` (`0x04`) gates `.takx` PCM MD5 checking, and `Lossy` (`0x20`) gates `LossyQuality` validation.
- **Trailing bytes after `StreamFooter`:** Encoders MUST NOT emit bytes after `StreamFooter`. Sequential decoders stop parsing once `StreamFooter` (`0xFF`) is verified; bytes after `StreamFooter` are ignored during sequential decode. A decoder that opens a seekable file takes the length and the seek table from that same first `StreamFooter` (§2.5), so a second stream or other data behind it changes neither. A program that rewrites a file MUST NOT drop such bytes without saying so. No tag block is defined for this place; tags are `TagMeta` chunks before `StreamFooter`.

### 2.1 `StreamHeader` (34 Bytes)

| Offset | Size | Type | Field | Normative Rules |
| :---: | :---: | :--- | :--- | :--- |
| `0` | 4 | bytes | `Magic` | MUST equal ASCII `"TKX2"` (`54 4B 58 32`). Other magics (including `"TKX1"`) MUST be rejected. |
| `4` | 1 | `u8` | `Version` | MUST equal `2`. |
| `5` | 1 | `u8` | `Flags` | Bitmask (see below). Bits `6..7` (`0xC0`) MUST be `0`. |
| `6` | 1 | `u8` | `SampleFormat` | `0=Int8`, `1=Int16`, `2=Int24`, `3=Int32`, `4=Float32`, `5=Float64`. Values `> 5` MUST be rejected. |
| `7` | 1 | `u8` | `BitsPerSample` | MUST match `SampleFormat`: `Int8 -> 8`, `Int16 -> 16`, `Int24 -> 24`, `Int32 -> 32`, `Float32 -> 32`, `Float64 -> 64`. |
| `8` | 4 | `u32` | `SampleRate` | MUST be in `[1, 768000]` Hz. |
| `12` | 2 | `u16` | `Channels` | MUST be in `[1, 32]`. |
| `14` | 4 | `u32` | `ChannelMask` | WAVEFORMATEXTENSIBLE speaker bitmask (`0` if unspecified). |
| `18` | 8 | `u64` | `TotalSamples` | Advisory per-channel sample count (`0` allowed if written to non-seekable output; authoritative count is in `StreamFooter`). |
| `26` | 1 | `u8` | `LossyQuality` | When `Lossy` flag (`0x20`) is set, MUST be in `[0, 5]` (values `> 5` MUST be rejected). When `Lossy` flag is clear, encoder writes `0` and decoders ignore this byte. |
| `27` | 3 | bytes | `Reserved` | Zero-filled by encoder (`00 00 00`); ignored by decoders (covered by `HeaderCRC32`). |
| `30` | 4 | `u32` | `HeaderCRC32` | MUST equal `crc32_ieee(header[0..29])`. |

**`Flags` bit definitions (offset `5`):**

| Bit | Mask | Name | Meaning |
| :---: | :---: | :--- | :--- |
| `0` | `0x01` | `HasWaveMeta` | Stream includes a `WaveMeta` (`0x01`) chunk preserving RIFF/RF64 header and trailer bytes. |
| `1` | `0x02` | `HasSeekTable` | Stream includes a `SeekTable` (`0x02`) chunk referenced by `StreamFooter.SeekTableOffset`. |
| `2` | `0x04` | `HasMd5` | `StreamFooter.MD5` contains a valid PCM MD5 digest. |
| `3` | `0x08` | `ExactFile` | Original RIFF/RF64 file can be reconstructed byte-for-byte as `WaveMeta.head \|\| PCM \|\| WaveMeta.tail`. Set only when both header and trailer (if any) were captured within the 256 MiB `WaveMeta` limit. |
| `4` | `0x10` | `HasTags` | Stream includes a `TagMeta` (`0x03`) chunk. |
| `5` | `0x20` | `Lossy` | Stream contains perceptually quantized audio (`.takxc` sidecar may restore lossless PCM). |
| `6..7` | `0xC0` | Reserved | MUST be `0`. |

### 2.2 Generic Chunk Framing

Every chunk except `StreamFooter` (`0xFF`) uses this 13-byte envelope:

| Offset | Size | Type | Field | Description |
| :---: | :---: | :--- | :--- | :--- |
| `0` | 1 | `u8` | `ChunkType` | In `.takx`: `0x01=WaveMeta`, `0x02=SeekTable`, `0x03=TagMeta`, `0x10=AudioFrame`. Any other non-`0xFF` type — **including `0x11` (`CorrFrame`)** — MUST be rejected in `.takx` during both sequential decode and `--seek`. |
| `1` | 8 | `u64` | `PayloadLength` | Byte length `N` of `Payload`. Safety caps (enforced on both encode and decode, including `inspect_stream` and `--seek`): `WaveMeta <= 256 MiB` (`268,435,456`), all other chunks `<= 64 MiB` (`67,108,864`). |
| `9` | `N` | bytes | `Payload` | Chunk-specific data. |
| `9+N` | 4 | `u32` | `ChunkCRC32` | MUST equal `crc32_chunk(ChunkType, N, Payload)`. For `AudioFrame` and `CorrFrame`, CRC-32 MUST be verified before acting on frame header fields (`start_sample`, `n_samples`). |

### 2.3 Chunk Payloads

#### `WaveMeta` (`ChunkType = 0x01`)

| Offset | Size | Type | Field |
| :---: | :---: | :--- | :--- |
| `0` | 8 | `u64` | `head_len` (RIFF/RF64 bytes up to and including `"data"` chunk size field) |
| `8` | 8 | `u64` | `tail_len` (trailing chunks following PCM data) |
| `16` | `head_len` | bytes | `head` |
| `16+head_len` | `tail_len` | bytes | `tail` |

**Validation (overflow-free, over unbounded integers):**
- `PayloadLength >= 16` and `PayloadLength <= 268,435,456` (`256 MiB`).
- `head_len <= PayloadLength - 16` and `tail_len == PayloadLength - 16 - head_len`.

**WAV/RF64 reconstruction rule:**
- When full non-range decode with metadata restoration is active:
  1. If a `.takxc` sidecar is attached, `CorrHeader.Flags & ExactFile` is set, and a valid leading `WaveMeta` chunk precedes the first `CorrFrame` (even if `head_len == 0`), the decoder emits `.takxc` `WaveMeta.head`, followed by canonical decoded PCM bytes, followed by `.takxc` `WaveMeta.tail`.
  2. Otherwise, if `StreamHeader.Flags & ExactFile` (`0x08`) is set and a valid leading `WaveMeta` chunk precedes the first `AudioFrame` (even if `head_len == 0`), the decoder emits `.takx` `WaveMeta.head`, followed by canonical decoded PCM bytes, followed by `.takx` `WaveMeta.tail`.
  3. In all other cases (`ExactFile` clear, no leading `WaveMeta`, metadata restoration disabled, or `--seek` range decode), the decoder emits a synthesized canonical RIFF/RF64 WAVE header followed by canonical PCM bytes and no trailer.
- **Synthesized canonical WAV/RF64 header layout (byte-for-byte):** Let `bytes_per_sample = BitsPerSample / 8`, `block_align = Channels * bytes_per_sample`, `data_bytes = num_samples * block_align`, `byte_rate = SampleRate * block_align` (truncated to `u32`), `is_float = (SampleFormat in {4, 5})`, `extensible = (Channels > 2 or ChannelMask != 0)`, `fmt_chunk_sz = 40 if extensible else 16`, and `is_rf64 = (data_bytes > 0xFFFFFF00)`. Let `riff_payload = 4 + (36 if is_rf64 else 0) + (8 + fmt_chunk_sz) + 8 + data_bytes`.
  - Bytes `0..11`: `"RF64"` + `u32(0xFFFFFFFF)` + `"WAVE"` if `is_rf64`, else `"RIFF"` + `u32(riff_payload)` + `"WAVE"`.
  - If `is_rf64`: 36-byte `"ds64"` chunk: `"ds64"` + `u32(28)` + `u64(riff_payload)` + `u64(data_bytes)` + `u64(num_samples)` + `u32(0)`.
  - `"fmt "` chunk: `"fmt "` + `u32(fmt_chunk_sz)` + `u16(0xFFFE if extensible else (3 if is_float else 1))` + `u16(Channels)` + `u32(SampleRate)` + `u32(byte_rate)` + `u16(block_align)` + `u16(BitsPerSample)`. If `extensible`, append `u16(22)` + `u16(BitsPerSample)` + `u32(ChannelMask)` + 16-byte KSDATAFORMAT subtype GUID (`01 00 00 00 00 00 10 00 80 00 00 AA 00 38 9B 71` for PCM, first byte `03` for IEEE float).
  - `"data"` chunk header: `"data"` + `u32(0xFFFFFFFF if is_rf64 else data_bytes)`.
  - Streaming seekable decoders that emit an initial synthesized header using advisory `StreamHeader.TotalSamples` MUST preserve the chosen RIFF vs RF64 header length when patching `num_samples` at EOF, and reject streams that overflow the 4 GiB RIFF header initially written instead of overwriting PCM bytes.

#### `TagMeta` (`ChunkType = 0x03`)

| Field | Type | Validation |
| :--- | :--- | :--- |
| `count` | `u32` | `count <= 65536`. |
| For `i` in `0..count-1`: | | |
| `  key_len` | `u32` | `1 <= key_len <= 1,048,576` (`1 MiB`). |
| `  val_len` | `u32` | `0 <= val_len <= 16,777,216` (`16 MiB`). |
| `  key` | `u8[key_len]` | UTF-8 key bytes. |
| `  val` | `u8[val_len]` | UTF-8 value bytes. |

**Validation:** `PayloadLength <= 64 MiB`; total consumed bytes MUST equal `PayloadLength` (no truncation and no trailing bytes). Encoders MUST validate all tag counts, key/value lengths, and total payload size before emitting the chunk.

#### `AudioFrame` (`ChunkType = 0x10`)

| Offset | Size | Type | Field | Validation |
| :---: | :---: | :--- | :--- | :--- |
| `0` | 8 | `u64` | `start_sample` | Starting per-channel sample index. Sequential decode requires `start_sample == expected_next_sample`. |
| `8` | 4 | `u32` | `n_samples` | Samples per channel in this frame. MUST be in `[1, 65536]`. |
| `12` | `N-12` | bytes | `FrameBody` | Integer frame (§3), Float32 frame (§5.1), or Float64 frame (§5.2) according to `StreamHeader.SampleFormat`. |

**Validation & trailing bytes:** `12 <= PayloadLength <= 64 MiB`; `ChunkCRC32` is verified before validating `PayloadLength >= 12`, `start_sample`, and `n_samples`. Encoders MUST NOT append unused trailing bytes after the parsed end of `FrameBody`; conforming decoders ignore any trailing bytes remaining in `FrameBody` after all channel data has been decoded.

#### `SeekTable` (`ChunkType = 0x02`)

Let `kMaxSeekTableEntries = 11,184,808` (`floor((67,108,864 - 12) / 6)`, the exact maximum entry count that fits within the 64 MiB non-`WaveMeta` chunk payload cap).

| Case | Layout | Validation |
| :--- | :--- | :--- |
| Empty (`count == 0`) | `count: u32 = 0` | `PayloadLength` MUST equal `4`. |
| Non-empty (`1 <= count <= 11,184,808`) | `count: u32`, `base_offset: u64`, then `count` entries of `(delta_offset: u32, n_samples_minus_1: u16)` | `PayloadLength` MUST equal `12 + 6 * count` (`<= 67,108,860 <= 64 MiB`). |

**Encoder policy for streams with `> 11,184,808` frames:** If a stream exceeds `11,184,808` frames, the encoder MUST omit the `SeekTable` chunk, write `StreamFooter.SeekTableOffset = 0`, and — when writing to a seekable output — clear `HasSeekTable` (`0x02`) in `StreamHeader.Flags` (propagating any header-patch write error rather than ignoring it). On non-seekable outputs (e.g., `stdout`), `StreamFooter.SeekTableOffset == 0` is authoritative and signals the absence of a seek table even if `HasSeekTable` could not be cleared retroactively.

Entry reconstruction:
```text
cur_off = base_offset
cur_sample = 0
for i in 0 .. count-1:
    cur_off += entry[i].delta_offset        // entry[0].delta_offset is 0
    n_samples = u32(entry[i].n_samples_minus_1) + 1
    seek_table[i] = { start_sample = cur_sample, file_offset = cur_off, n_samples = n_samples }
    cur_sample += n_samples
```

Each `file_offset` points directly to the `ChunkType` (`0x10` or `0x11`) byte of that frame's chunk in the file.

### 2.4 `StreamFooter` (49 Bytes, `ChunkType = 0xFF`)

`StreamFooter` does **not** carry a `PayloadLength` field; encountering `0xFF` at a chunk boundary immediately parses the remaining 48 bytes:

| Offset | Size | Type | Field | Validation |
| :---: | :---: | :--- | :--- | :--- |
| `0` | 1 | `u8` | `Type` | MUST equal `0xFF`. |
| `1` | 8 | `u64` | `TotalSamples` | MUST equal total decoded per-channel samples. |
| `9` | 8 | `u64` | `TotalFrames` | MUST equal total decoded `AudioFrame` count. |
| `17` | 8 | `u64` | `SeekTableOffset` | Byte offset of `SeekTable` chunk (`0` if absent). |
| `25` | 16 | bytes | `MD5` | Canonical PCM MD5 digest when `HasMd5` is set; 16 zero bytes when `HasMd5` is clear. |
| `41` | 4 | `u32` | `FooterCRC32` | MUST equal `crc32_ieee(footer[0..40])`. |
| `45` | 4 | bytes | `FooterMagic` | MUST equal ASCII `"2XKT"` (`32 58 4B 54`). |

### 2.5 Random-Access Seek Semantics (`--seek`)

When decoding a sample range `[start_sample, end_sample)`:

1. **Non-seekable input (e.g., `stdin`):** The decoder performs a full sequential decode (verifying all chunks, footer, and MD5 rules) and writes only samples intersecting `[start_sample, end_sample)` with a synthesized canonical WAV header.
2. **Seekable input:**
   - Verify file size `fsize >= 34 + 49 = 83`, then find the first `StreamFooter`. The final 49 bytes are it when they verify as a `StreamFooter`, the `SeekTable` chunk at its `SeekTableOffset` ends right before it and lists `TotalFrames` frames and `TotalSamples` samples, only `WaveMeta` and `TagMeta` chunks precede the first listed frame, and the first and the last listed frame are where the table says. Otherwise follow the chunk lengths from offset `34` to the first `0xFF` chunk. If they lead to no valid `StreamFooter` (a damaged file), use the final 49 bytes, which MUST verify.
   - Clamp `range_start = min(start_sample, footer.TotalSamples)` and `range_end = min(end_sample, footer.TotalSamples)` (or `footer.TotalSamples` when no end is specified). If `range_end < range_start`, reject. (The `takc --seek` CLI additionally validates `start < end` before calling the library.) Let `want_samples = range_end - range_start`. If `want_samples == 0`, emit 0 PCM samples (synthesized WAV header only).
   - **SeekTable lookup:** If `HasSeekTable` is set, `SeekTableOffset >= 34`, `fsize >= 13`, and `SeekTableOffset < fsize - 13`, seek to `SeekTableOffset`, read chunk type `0x02`, payload length `<= 64 MiB`, payload, and CRC-32. If the read succeeds, CRC-32 matches, `parse_seek_table_payload` succeeds, and the table is non-empty, binary-search for the first entry with `entry.start_sample + entry.n_samples > range_start` and seek to `entry.file_offset` (or to `StreamFooter` if past the end).
   - **Linear-scan fallback:** If no usable `SeekTable` was loaded (absent, out of range, oversized, truncated, or corrupt CRC/payload), clear stream EOF/fail error state, seek to offset `34` (immediately after `StreamHeader`), and scan sequentially from there.
   - **Mandatory scan & frame checks:** While reading chunks until `decoded_samples == want_samples` (or `0xFF` / EOF):
     - Non-`AudioFrame` chunks MUST have type in `{0x01, 0x02, 0x03}`, obey the per-type size cap (`256 MiB` for `0x01`, `64 MiB` for `0x02`/`0x03`), and pass `ChunkCRC32` verification before being skipped. Any other chunk type (including `0x11`) MUST be rejected.
     - Each `AudioFrame` (`0x10`) MUST obey `<= 64 MiB`, pass `ChunkCRC32`, have `PayloadLength >= 12`, and `1 <= f_n <= 65536`. Frames with `f_start + f_n <= range_start` are skipped (when scanning).
     - The first frame intersecting the range MUST satisfy `f_start <= range_start` (rejecting misplaced SeekTable entries or gaps before `range_start`).
     - Every subsequent frame MUST satisfy `f_start == expected_next_sample` (strict frame continuity).
     - After the loop terminates, if `decoded_samples != want_samples`, reject (truncated stream / short range).
   - **Hybrid `.takxc` under `--seek`:** Read and verify the final 65 bytes of `.takxc` as `CorrFooter`. If `StreamHeader.HasMd5` is set, require `CorrFooter.LossyMD5 == StreamFooter.MD5`. Attempt `.takxc` `SeekTable` lookup identically (clearing stream state and falling back to offset `62` if absent/unusable). Any skipped `.takxc` chunk MUST have type in `{0x01, 0x02, 0x03}`, obey its per-type cap, and pass `ChunkCRC32`. Each decoded `CorrFrame` (`0x11`) MUST pass `ChunkCRC32`, have `PayloadLength >= 12`, and match `(f_start, f_n)` of the paired `.takx` `AudioFrame`.

---

## 3. Integer Frame Format (`decode_int_frame`)

Used directly for `Int8`, `Int16`, `Int24`, and `Int32` streams, as the integer core layer of `Float32` and `Float64` frames (§5), and as the correction payload for integer hybrid `.takxc` frames (§6).

Let `C = Channels` (`1..32`) and `N = n_samples` (`1..65536`). All internal frame arithmetic operates on `i64` planar arrays `planar[0..C-1][0..N-1]`.

### 3.1 Frame Header and Decorrelation Syntax

1. **`hdr0` (`u8`):**
   - `common_wb = hdr0 & 0x1F` (`0..31` common trailing zero bits shifted out of all channels).
   - `frame_diff = (hdr0 >> 5) & 0x03` (`0`, `1`, or `2`; `3` MUST be rejected).
   - Bit `7` (`hdr0 & 0x80`) MUST be `0`.
2. **`decorr_type` (`u8`):** MUST be in `0..7`. Modes `{1, 2, 3, 5, 6, 7}` are stereo-only and MUST be rejected if `C != 2`.

| `decorr_type` | Mode | Forward Transform | Inverse Transform (Decoder) |
| :---: | :--- | :--- | :--- |
| `0` | Independent | None | None |
| `1` | Left-Side (2 ch) | `c1 = R - L` | `R = c1 + L` (`planar[1][i] += planar[0][i]`) |
| `2` | Right-Side (2 ch) | `c0 = L - R` | `L = c0 + R` (`planar[0][i] += planar[1][i]`) |
| `3` | Mid-Side (2 ch) | `S = L - R; M = R + (S >> 1)` | `R = M - (S >> 1); L = R + S` |
| `4` | Spanning Forest FIR | Acyclic directed edges `child -= FIR(parent)` | Apply each edge in stored order: `child += FIR(parent)` |
| `5` | M-S + 1 FIR Edge (2 ch) | M-S then 1 edge `child -= FIR(parent)` | Apply edge `child += FIR(parent)`, then inverse M-S |
| `6` | 3-Step Reversible Lifting (2 ch) | `S1 = L - P1(R); M2 = R + U2(S1); S3 = S1 - P3(M2); [0]=M2, [1]=S3` | Fixed plane order ignoring edges' `parent`/`child`: (1) `S1 = planar[1] + FIR(planar[0], e[2])`, (2) `R = planar[0] - FIR(S1, e[1])`, (3) `L = S1 + FIR(R, e[0])`; output `[0]=L, [1]=R` |
| `7` | Sub-Block M-S + FIR (2 ch) | M-S, then `B` sub-block edges `0 -> 1` on `S` | For `b=0..B-1`, apply `e[b]` (`add`, parent `planar[0]`, child `planar[1]`) over `[b*blen, min(N, (b+1)*blen))` if `n_taps > 0`, then inverse M-S |

3. **`DecorrEdge` record:**
   - `parent` (`u8`), `child` (`u8`): MUST satisfy `parent < C`, `child < C`, `parent != child`.
   - `delay` (`i8`): MUST be in `[-12, +12]`. (Validated even when `n_taps == 0`; ignored by `apply_edge_fir_range` when `n_taps == 0`.)
   - `n_taps` (`u8`): MUST be in `{0, 1, 3, 5, 9, 15, 23, 31}`.
   - `taps[0..n_taps-1]` (`i16 LE` each, Q13 signed weights).
4. **Edge list (present only for `decorr_type` in `{4, 5, 6, 7}`):**
   - `n_edges` (`u8`):
     - Mode `4`: `n_edges < C`; every `child` MUST be distinct; graph MUST be acyclic.
     - Mode `5`: `n_edges` MUST equal `1`.
     - Mode `6`: `n_edges` MUST equal `3` (`e[0]=P1`, `e[1]=U2`, `e[2]=P3`). Each of the 3 edges MUST pass standard `DecorrEdge` syntax validation (`parent < 2`, `child < 2`, `parent != child`, `|delay| <= 12`, valid `n_taps`), while the inverse lifting steps ignore the stored `parent`/`child` values and always read/write the fixed planes specified in the table above.
     - Mode `7`: `n_edges = B` MUST be in `[2, 8]`; every edge MUST have `parent == 0` and `child == 1`; `blen = (N + B - 1) / B`.
   - Followed by `n_edges` `DecorrEdge` records.
5. **Post-LPC residual cross-channel FIR:**
   - `post_fir_flag` (`u8`): MUST be `0` or `1`.
   - If `1`: one `DecorrEdge` record (`post_edge`).

**Exact `DecorrEdge` arithmetic (`apply_edge_fir_range`):**
- If `n_taps == 0` (`delay` is ignored): direct difference/sum over `[s0, s1)`: `child[i] = child[i] + parent[i]` (decode `add`) or `child[i] = child[i] - parent[i]` (decode `sub`, used for lifting step `U2`).
- If `n_taps > 0`: let `half_w = n_taps / 2` and `d = delay`. For each `i` in `[s0, s1)`:
  ```text
  sum = 4096
  for t in 0 .. n_taps-1:
      idx = i - d + (t - half_w)
      if 0 <= idx < N:
          sum += i64(taps[t]) * parent[idx]
  pred = sum >> 13
  child[i] = child[i] + pred   // (or child[i] - pred for lifting step U2)
  ```
- **Safety limit (applies to BOTH `n_taps == 0` and `n_taps > 0`):** Each updated `child[i]` MUST satisfy `|child[i]| <= kSampleSafetyLimit` (`2^42`).

### 3.2 Deterministic Channel Topology (`ch_order` and `parent_of`)

Channels are serialized and decoded in topological order `ch_order` so that each child channel's parent residuals are already decoded:

- `decorr_type == 0`: `ch_order = [0, 1, ..., C-1]`, `parent_of[c] = -1`.
- `decorr_type == 1, 3, 6, 7`: `ch_order = [0, 1]`, `parent_of = [-1, 0]`.
- `decorr_type == 2`: `ch_order = [1, 0]`, `parent_of = [1, -1]`.
- `decorr_type == 4, 5`: `parent_of[e.child] = e.parent` for each edge `e`. `ch_order` lists all root channels (`parent_of[c] == -1`) in ascending channel index order, followed by `e.child` for each edge `e` in stored edge order. The decoder MUST verify that `ch_order` is a valid topological sort (every `parent_of[c] >= 0` appears strictly before `c`).

### 3.3 Per-Channel Syntax (Repeated for `ch` in `ch_order`)

1. **`ch_hdr` (`u8`):**
   - Bit `0` (`0x01`): `all_zero`. If `1`, `planar[ch][0..N-1] = 0`, bits `1..7` of `ch_hdr` are ignored by the decoder (zero-filled by the encoder), and **no further bytes exist for this channel**.
   - Bits `1..5` (`(ch_hdr >> 1) & 0x1F`): `extra_wb` (`0..31` channel-specific trailing zero bits).
   - Bit `6` (`0x40`): `pre_diff` (1st-order per-channel differencing applied before temporal prediction).
   - Bit `7` (`0x80`): `multi` (`0` = 1 subframe of length `N`; `1` = explicit subframe partition).

2. **`nlms_hdr` (`u8`) and optional Stage 4 / `RangeClamp` parameters:**
   - **If `(nlms_hdr & 0x80) == 0` (Legacy v2 64-tap NLMS):**
     - `nlms_mode = nlms_hdr & 0x03` (`0`=off, `1`=slow 64t, `2`=fast 64t, `3`=48t temporal + 16t cross-channel).
     - `nlms_shift = (nlms_hdr >> 2) & 0x1F` (MUST be `<= 24`).
   - **If `(nlms_hdr & 0x80) != 0` (v2.1 Extended Cascaded Huber-NLMS + `RangeClamp`):**
     - Bits `4..6` (`nlms_hdr & 0x70`) MUST be `0`.
     - `n_stages = nlms_hdr & 0x07` (MUST be `<= 4`).
     - `has_clamp = (nlms_hdr & 0x08) != 0`.
     - Followed by `n_stages` × 3-byte `HuberNlmsStage` records:
       - `b0`: `tap_code = b0 & 0x07`, `mu_code = (b0 >> 3) & 0x07`, `batch_code = (b0 >> 6) & 0x01`, `leak = (b0 & 0x80) != 0`.
       - `b1`: `shift_s = i8(b1)` (MUST be in `[-8, +24]`).
       - `b2`: `huber_code = b2 & 0x0F`, `init_reg_code = (b2 >> 4) & 0x0F`.
     - If `has_clamp`:
       - `ctype` (`u8`):
         - `0`: `lo = -32768`, `hi = 32767` (no extra bytes).
         - `1`: `lo = i16 LE`, `hi = i16 LE` (4 bytes).
         - `2`: `lo = i32 LE`, `hi = i32 LE` (8 bytes).
         - Any other value MUST be rejected; `lo > hi` MUST be rejected.

3. **Subframe partition (if `multi == 1`):**
   - `n_sf` (`u8`): MUST be in `[2, 16]`.
   - `n_sf - 1` lengths `sl[i]` (`u16 LE`): each MUST satisfy `sl[i] > 0` and running sum `< N`.
   - Final subframe length is `sl[n_sf - 1] = N - sum(sl[0..n_sf-2])`.

4. **Subframe predictor parameters (for each subframe `sf = 0..n_sf-1` starting at offset `pos` with length `len`):**
   - **`sf_flags` (`u8`):**
     - Bits `0..1`: `grid_mode` (`0..3`, PARCOR companding grid; ignored when `is_direct == 1`).
     - Bit `2` (`0x04`): `has_dsh`. If `1`, read `dshift` (`u8`, MUST be in `[1, 12]`); else `dshift = 0`.
     - Bit `3` (`0x08`): `has_ltp` (Stage 2 3-tap pitch predictor present).
     - Bit `4` (`0x10`): `has_sparse` (Stage 3 sparse long-lag LPC present).
     - Bit `5` (`0x20`): `is_q15` (PARCOR expansion uses `qbits = 15` instead of `13`; ignored when `is_direct == 1`).
     - Bit `6` (`0x40`): `is_direct` (Direct Q15 LPC taps instead of PARCOR).
     - Bit `7` (`0x80`): reserved, MUST be `0`.
   - **Stage 1 Dense LPC parameters:**
     - **If `is_direct == 1` (`unpack_direct_lpc_q15`):**
       - `grid_mode` and `is_q15` are ignored; `qbits` is always `15`.
       - `P` (`u8`, MUST be `<= 252` and `<= pos + len`).
       - If `P > 0`: 1-or-2-byte length `nbytes`: read `b0`; if `(b0 & 0x80) != 0`, `nbytes = (b0 & 0x7F) | (u16(b1) << 7)` else `nbytes = b0`. MUST satisfy `nbytes <= 1024`.
       - Within `nbytes` via `FastBitReader`, for `g = 0, 4, 8, ... < P` (`cnt = min(4, P - g)`):
         - Read 5-bit `code`. If `code == 0`, all `cnt` taps are `0`. Else `code` MUST be `<= 19`, `w = code + 1` (`2..20`), and read `cnt` signed `w`-bit two's-complement taps (`(raw ^ sign_bit) - sign_bit`), each MUST be in `[-524287, +524287]`.
       - Any remaining bits or trailing bytes within `nbytes` after the final group are zero-filled by the encoder and ignored by the decoder.
       - Sets `qbits = 15`, `c_rev32[P - 1 - j] = c_lag[j]` (trimmed of trailing zeros), and `prog_rev` empty.
     - **If `is_direct == 0` (`unpack_parcor_codes` + `expand_parcor_levinson`):**
       - `P` (`u8`, MUST be `<= 252` and `<= pos + len`).
       - If `P > 0`: 1-or-2-byte `nbytes <= 1024` (same encoding as direct LPC).
       - Within `nbytes` via `FastBitReader`, for `g = 0, 4, 8, ... < P` (`cnt = min(4, P - g)`):
         - Let `small_hdr = (parcor_code_limit(g, grid_mode) <= 127)`.
         - `hdr_bits = small_hdr ? 3 : 4`; `max_code = small_hdr ? 7 : 11`.
         - Read `hdr_bits`-bit `code`. If `code == 0`, all `cnt` codes are `0`. Else `code` MUST be `<= max_code`, `w = code + 1`, read `cnt` signed `w`-bit values `q[g + j]`, each MUST satisfy `|q[g + j]| <= parcor_code_limit(g + j, grid_mode)`.
       - Any remaining bits or trailing bytes within `nbytes` after the final group are zero-filled by the encoder and ignored by the decoder.
       - Expand `q` via exact integer Levinson-Durbin (§3.4) with `qbits = is_q15 ? 15 : 13` and `need_progressive = (pos == 0)`.
   - **Stage 2 LTP Pitch (if `has_ltp == 1`):**
     - `pitch_lag` (`u16 LE`): MUST satisfy `32 <= pitch_lag <= 2048` and `pitch_lag + 1 < len`.
     - `pitch_taps[0..2]` (`3 × i16 LE`, Q10 signed taps).
   - **Stage 3 Sparse LPC (if `has_sparse == 1`):**
     - `k_sparse` (`u8`): MUST be in `[1, 8]`.
     - `k_sparse` pairs `(sp_lag: u16 LE, sp_tap: i16 LE)`, each `sp_lag` MUST be in `[1, 512]`.

5. **Channel Residual Block:**
   - `res_len` (`u32 LE`), followed by `res_len` bytes decoded by `decode_residuals` (§4) into `planar[ch][0..N-1]`, passing `parent_final = planar[parent_of[ch]]` if `parent_of[ch] >= 0` and the parent channel is not `all_zero` (else `nullptr`).
   - Every decoded residual MUST satisfy `|r| <= kSampleSafetyLimit`.

### 3.4 Exact PARCOR Companding & Integer Levinson-Durbin Expansion

**Code magnitude limits `parcor_code_limit(m, grid_mode)`:**

| `grid_mode` | `m < 2` | `2 <= m < 4` | `4 <= m < 8` | `8 <= m < 32` | `m >= 32` |
| :---: | :---: | :---: | :---: | :---: | :---: |
| `0` | `511` | `127` | `63` | `63` | `63` |
| `1` | `1023` | `255` | `255` | `127` | `127` |
| `2` | `2047` | `2047` | `2047` | `2047` | `1365` |
| `3` | `511` | `63` | `31` | `31` | `31` |

**Dequantization `dequant_parcor_q15(m, q, grid_mode)`** (let `a = |q|`, output sign matches `q`, clamped to `mag <= 32764`):
- `grid_mode == 3`:
  - `m < 2`: `ac = min(a, 511)`; if `ac <= 256`: `ac * 96`; else if `ac <= 384`: `24576 + (ac - 256) * 48`; else `30720 + (ac - 384) * 16`.
  - `m < 4`: `min(a, 63) * 512`.
  - `m >= 4`: `min(a, 31) * 1024`.
- `grid_mode == 0`:
  - `m < 2`: same piecewise formula as `grid_mode == 3`.
  - `m < 4`: `min(a, 127) * 256`.
  - `m >= 4`: `min(a, 63) * 512`.
- `grid_mode == 1`:
  - `m < 2`: `ac = min(a, 1023)`; if `ac <= 512`: `ac * 48`; else if `ac <= 768`: `24576 + (ac - 512) * 24`; else `30720 + (ac - 768) * 8`.
  - `m < 8`: `min(a, 255) * 128`.
  - `m >= 8`: `min(a, 127) * 256`.
- `grid_mode == 2`:
  - `m < 2`: `ac = min(a, 2047)`; if `ac <= 1024`: `ac * 24`; else if `ac <= 1536`: `24576 + (ac - 1024) * 12`; else `30720 + (ac - 1536) * 4`.
  - `m < 8`: `ac = min(a, 2047)`; if `ac <= 1536`: `ac * 18`; else `27648 + (ac - 1536) * 10`.
  - `m < 32`: `min(a, 2047) * 16`.
  - `m >= 32`: `min(a, 1365) * 24`.

**Exact Q20 Levinson-Durbin expansion (`expand_parcor_levinson`):**
Trim trailing zero codes from `q` so `P` is the effective order. Let `q_shift = 20 - qbits` (`7` for Q13, `5` for Q15), `q_round = 1 << (q_shift - 1)`, and `kMaxLevinsonCoeff = 2^48 = 281,474,976,710,656`. Maintain `a[0..P-1] = 0` in Q20. Intermediate products `Km * am`, `Km * aj`, and `Km * a[mid]` MUST be evaluated in exact 128-bit (or arbitrary-precision) signed integer arithmetic prior to `(+ 16384) >> 15` so 64-bit signed overflow cannot occur; after every coefficient update, if `|a[k]| > kMaxLevinsonCoeff`, the decoder MUST reject the frame:
```text
for m in 0 .. P-1:
    Km = i128(dequant_parcor_q15(m, q[m], grid_mode))
    for j in 0 .. (m/2)-1:
        aj = i128(a[j]); am = i128(a[m - 1 - j])
        nj = aj + ((Km * am + 16384) >> 15)
        nm = am + ((Km * aj + 16384) >> 15)
        require(|nj| <= 2^48 and |nm| <= 2^48)
        a[j] = i64(nj); a[m - 1 - j] = i64(nm)
    if (m & 1) != 0:
        mid = m / 2
        nmid = i128(a[mid]) + ((Km * i128(a[mid]) + 16384) >> 15)
        require(|nmid| <= 2^48)
        a[mid] = i64(nmid)
    a[m] = i64(Km << 5)
    ord = m + 1
    if need_progressive and ord < P:
        for j in 0 .. ord-1:
            prog_rev[ord][ord - 1 - j] = clamp(-((a[j] + q_round) >> q_shift), -16777215, 16777215)
for j in 0 .. P-1:
    c_rev32[P - 1 - j] = clamp(-((a[j] + q_round) >> q_shift), -16777215, 16777215)
```

### 3.5 Exact Inverse Predictor Stack (Full Frame Reconstruction Order)

After all channel entropy streams are decoded in `ch_order`:

#### Step A: Invert Stage 4 (NLMS / Cascaded Huber-NLMS) in `ch_order`

For each non-zero channel `ch` in `ch_order`, let `par_lpc` be `planar[parent_of[ch]]` (which has already completed Step A!) if `parent_of[ch] >= 0` and parent is not `all_zero`, else `nullptr`:

1. **Legacy v2 64-tap NLMS (`ext_v21 == false` and `nlms_mode != 0`):**
   - If `nlms_mode == 3` and `par_lpc == nullptr`: MUST reject.
   - `mu = {1: 640, 2: 1664, 3: 1152}[nlms_mode]`, `temp_taps = (nlms_mode == 3) ? 48 : 64`.
   - `clamp_reg16(v, sh) = i16(clamp(v >> sh, -16383, 16383))`.
   - Zero-init `w[0..63] = 0`, `hist[0..temp_taps+N-1] = 0`; if `nlms_mode == 3`, precompute `par16[i] = clamp_reg16(par_lpc[i], nlms_shift)`.
   - For `i = 0 .. N-1`:
     - `x_reg[0..temp_taps-1] = hist[i .. i+temp_taps-1]`; if `nlms_mode == 3`, `x_reg[48+k] = par16[clamp(i - 8 + k, 0, N - 1)]` for `k = 0..15`.
     - `sum32 = 2048 + sum_{j=0..63}(i32(w[j]) * i32(x_reg[j]))`.
     - `pred = i64(u64(i64(sum32 >> 12)) << nlms_shift)`.
     - `r_val = in[i]`; `e_val = r_val + pred` (check `|e_val| <= kSampleSafetyLimit`); `out[i] = e_val`.
     - If `r_val != 0`:
       - **Normative energy `E`:** Exact 64-bit unsigned sum (no 32-bit intermediate wrap on any SIMD or scalar implementation): `E = sum_{j=0..63}(u64(i64(x_reg[j]) * i64(x_reg[j])))`. *(Compatibility note: `takc 2.0.0` on AVX2 hosts summed each 32-tap half in signed 32-bit lanes before widening, which wrapped when 32 regressors averaged `> 11,585`. Exact 64-bit `E` is normative from `2.2.x` onward while keeping the `TKX2` format magic; such saturated `2.0.0` AVX2 legacy-NLMS streams decode to different PCM and fail default MD5 verification. Encoders `>= 2.1.0` do not emit legacy 64-tap NLMS.)*
       - `denom = (E >> 8) + 256`.
       - `r_sh = clamp(r_val >> nlms_shift, -2^30, 2^30)`.
       - `g = i16(clamp((r_sh * mu) / i64(denom), -16384, 16384))` where `/` truncates toward zero (§1.1).
       - If `g != 0`: for `j = 0..63`, `dw = (i32(x_reg[j]) * i32(g) + 16384) >> 15`, `w[j] = clamp(w[j] + dw, -1900, 1900)`.
     - `hist[temp_taps + i] = clamp_reg16(e_val, nlms_shift)`.

2. **v2.1 Cascaded Block-Tiled Q15 Huber-NLMS (`ext_v21 == true`):**
   - Apply stages **in reverse order** `s = n_stages - 1` down to `0` in-place on `planar[ch]`.
   - Constants and per-stage parameters:
     - `kHuberTaps[8]    = {16, 32, 64, 128, 256, 512, 32, 64}`
     - `kHuberIsCross[8] = {false, false, false, false, false, false, true, true}`
     - `kHuberMu[8]      = {16, 28, 48, 80, 128, 192, 288, 416}`
     - `kRecipQ15[16]    = {31775, 29959, 28340, 26887, 25575, 24385, 23302, 22310, 21400, 20560, 19784, 19065, 18396, 17772, 17190, 16644}`
     - `T = kHuberTaps[tap_code]`, `is_cross = kHuberIsCross[tap_code]`, `mu_q10 = kHuberMu[mu_code]`.
     - Block size `B`: `1` if `(tap_code == 0 && batch_code == 0)`; else `4` if `batch_code == 0`; else `8`.
     - `reg_eps = 16ULL << init_reg_code`; `huber_q2 = (huber_code == 0) ? 0 : (6 + 2 * (huber_code - 1))`.
   - Bidirectional scaling helpers for `shift_s` in `[-8, +24]`:
     - `scale_reg16_bi(v, s)`: if `s >= 0`, `sv = v >> s`; else `sv = clamp(v, -2^30, 2^30) << (-s)`; return `i16(clamp(sv, -16383, 16383))`.
     - `scale_pred_q15_bi(dot, s)`: if `s >= 15`, `clamp(dot, -2^38, 2^38) << (s - 15)`; else `(dot + (1 << (14 - s))) >> (15 - s)`.
     - `scale_err_bi(r, s)`: if `s >= 0`, `clamp(r >> s, -65535, 65535)`; else `clamp(clamp(r, -65535, 65535) << (-s), -65535, 65535)`.
   - State initialization: `w[0..T-1] = 0`, `reg[0..N+T+15] = 0`, `err_ema = 256`, `E = 0`.
     - If `is_cross`: require `par_lpc != nullptr`; place `scale_reg16_bi(par_lpc[idx], shift_s)` at `reg[T/2 + idx]` for `idx = 0..N-1` (zero-padded before and after), and initialize `E = sum_{j=0..T-1}(u64(i64(reg[j])^2))`.
   - Block loop for `i = 0, B, 2B, ... < N` (`cnt = min(B, N - i)`):
     - `E_blk = (E >> 6) + reg_eps`; `bw = bit_width(E_blk)`; `inv_mul = mu_q10 * kRecipQ15[(E_blk >> (bw - 5)) & 15]`.
     - `thresh = (huber_q2 > 0) ? max(4, (err_ema * huber_q2) >> 6) : 65535`.
     - `abs_sum = 0`; for `k = 0..cnt-1`:
       - `dot = sum_{j=0..T-1}(i64(w[j]) * i64(reg[i + k + j]))`
       - `pred = scale_pred_q15_bi(dot, shift_s)`
       - `r_val = ch[i + k]`; `e_val = r_val + pred` (check `|e_val| <= kSampleSafetyLimit`); `ch[i + k] = e_val`.
       - `r_s = scale_err_bi(r_val, shift_s)`; `abs_sum += |r_s|`.
       - `r_clip = (huber_q2 > 0) ? clamp(r_s, -thresh, thresh) : r_s`.
       - `g_blk[k] = (r_clip == 0) ? 0 : clamp((r_clip * inv_mul) >> bw, -4096, 4096)`.
       - `x_out = reg[i + k]`; if `!is_cross`: `x_in = scale_reg16_bi(e_val, shift_s); reg[i + T + k] = x_in` else `x_in = reg[i + T + k]`.
       - `E = E + u64(i64(x_in) * i64(x_in)) - u64(i64(x_out) * i64(x_out))`.
     - If `huber_q2 > 0 && cnt == B`:
       - `B == 8`: `err_ema = (err_ema * 3 + (abs_sum << 1) + 2) >> 2`
       - `B == 4`: `err_ema = (err_ema * 7 + (abs_sum << 2) + 4) >> 3`
       - `B == 1`: `err_ema = (err_ema * 31 + (abs_sum << 4) + 16) >> 5`
     - Weight update (when `leak` or any `g_blk[k] != 0`):
       - For `j = 0..T-1`:
         - `wj = i32(w[j])`; if `leak`, `wj -= (wj >> 10)`.
         - `dw_sum = sum_{k=0..cnt-1, g_blk[k]!=0}((i32(reg[i + k + j]) * g_blk[k] + 16384) >> 15)`.
         - `w[j] = i16(clamp(wj + dw_sum, -16384, 16384))`.

#### Step B: Invert Post-LPC Residual Cross-Channel FIR

If `post_fir_flag == 1`, apply `apply_edge_add(planar[post_edge.parent], planar[post_edge.child], post_edge)`.

#### Step C: Per-Channel Temporal Subframes, `pre_diff`, and `extra_wb`

For each non-zero channel `ch = 0..C-1`:

1. For each subframe `sf = 0..n_sf-1` at `[pos, pos + len)`, invert in order **Stage 3 -> Stage 2 -> Stage 1**:
   - **Stage 3 Sparse LPC** (`if has_sparse`):
     For `i = 0..len-1` (`sf_ptr = planar[ch] + pos`):
     ```text
     sum = 512 + sum_{k=0..k_sparse-1, i >= sp_lags[k]}(i64(sp_taps[k]) * sf_ptr[i - sp_lags[k]])
     sf_ptr[i] += (sum >> 10)   // check |sf_ptr[i]| <= kSampleSafetyLimit
     ```
   - **Stage 2 LTP Pitch** (`if has_ltp`):
     For `i = pitch_lag + 1 .. len - 1`:
     ```text
     pred = (i64(p0) * sf_ptr[i - lag + 1] + i64(p1) * sf_ptr[i - lag] + i64(p2) * sf_ptr[i - lag - 1] + 512) >> 10
     sf_ptr[i] += pred          // check |sf_ptr[i]| <= kSampleSafetyLimit
     ```
   - **Stage 1 Dense LPC** (`if P > 0`):
     Let `rshift = qbits - dshift`, and `bias = (qbits == 13) ? 4096 : (1 << (qbits - dshift - 1))`.
     (Legacy Q13 always uses fixed rounding bias `4096` even when `dshift > 0`; Q15 uses `1 << (qbits - dshift - 1)`.)
     All dot-product sums in both warmup and main body MUST be accumulated in exact 128-bit (or arbitrary-precision) signed integer arithmetic before shifting right by `rshift`, clamping (when `RangeClamp` is active), and adding to the residual; the updated sample MUST satisfy `|v| <= kSampleSafetyLimit` (2^42) without signed overflow:
     - Warmup samples (only when `pos < P`, for `gi = pos .. min(pos + len, P) - 1`):
       - `gi == 0`: unchanged (no prediction and no `RangeClamp` applied; `planar[ch][0]` is untouched, still subject to the `|v| <= kSampleSafetyLimit` residual check already performed).
       - For `gi >= 1`:
         - If `gi < prog_rev.size()`: `pred = (i128(bias) + sum_{j=0..gi-1}(i128(prog_rev[gi][j]) * i128(planar[ch][j] >> dshift))) >> rshift`.
         - Else (whenever no progressive taps exist for `gi`: direct LPC, or any subframe with `pos > 0`): `pred = i128(planar[ch][gi - 1])`.
         - If `RangeClamp` active: `pred = clamp(pred, i128(lo), i128(hi))`.
         - `v = i128(planar[ch][gi]) + pred`; require `|v| <= kSampleSafetyLimit`; `planar[ch][gi] = i64(v)`.
     - Main body (`gi = max(pos, P) .. pos + len - 1`):
       ```text
       sum  = i128(bias) + sum_{j=0..P-1}(i128(c_rev32[j]) * i128(planar[ch][gi - P + j] >> dshift))
       pred = sum >> rshift
       if range_clamp.active: pred = clamp(pred, i128(range_clamp.lo), i128(range_clamp.hi))
       v = i128(planar[ch][gi]) + pred
       require(|v| <= kSampleSafetyLimit)
       planar[ch][gi] = i64(v)
       ```
2. **Channel `pre_diff`:** If `pre_diff == 1`, for `i = 1..N-1`: `planar[ch][i] += planar[ch][i - 1]` (check `|v| <= kSampleSafetyLimit`).
3. **Channel `extra_wb`:** If `extra_wb > 0`, verify `|v| <= (kSampleSafetyLimit >> extra_wb)` and shift `planar[ch][i] <<= extra_wb`.

#### Step D: Invert Multichannel Decorrelation, `frame_diff`, and `common_wb`

1. Invert `decorr_type` per §3.1 table.
2. Invert `frame_diff`: repeat `frame_diff` times (`0`, `1`, or `2`), for every channel `ch = 0..C-1` and `i = 1..N-1`: `planar[ch][i] += planar[ch][i - 1]` (check `|v| <= kSampleSafetyLimit`).
3. Invert `common_wb`: if `common_wb > 0`, for every channel and sample, verify `|v| <= (kSampleSafetyLimit >> common_wb)` and shift `planar[ch][i] <<= common_wb`.
4. Validate output PCM range (`Int8: [-128, 127]`, `Int16: [-32768, 32767]`, `Int24: [-8388608, 8388607]`, `Int32: [-2^31, 2^31-1]`) before packing.

---

## 4. Residual Entropy Coding (`decode_residuals`)

Every residual payload begins with a 1-byte `ResidualMode` (`data[0]`):

| Mode | Name | Primary Use |
| :---: | :--- | :--- |
| `0` | `AllZero` | Zero residual vectors (1 byte total). |
| `1` | `Constant` | Constant non-zero residual vectors (9 bytes total). |
| `2` | `GolombRice` | Short blocks (`<= 256` samples). |
| `3` | `Rans1Ctx` | Empirical 64-symbol 4-way rANS (discrete/sparse/float exception layers). |
| `4` | `ParametricGgdRans` | Legacy v2 parametric GGD 4-way rANS (`M = 4096`, 8-bit renorm, 4 shapes × 16 scales). |
| `5` | `FastRans16` | Default v2.1 parametric GGD 4-way rANS (`M = 2048`, 16-bit renorm, 8 shapes × 24 scales, Mag+Sign). |

Any `mode > 5` MUST be rejected.

**Normative slot-table construction rule (applies to Modes 3, 4, and 5):**
Given a frequency row `freq[0..S-1]` for a table of scale `M`:
```text
cum = 0
for sym in 0 .. S-1:
    f = freq[sym]
    for j in 0 .. f-1:
        dec_slots[cum + j] = (sym = sym, freq = f, bias = j)
    cum += f
```
All normative precomputed rows for Modes 4 (`kParamGgdFreqs[4][16][45]`) and 5 (`kFastGgdFreqs[8][24][25]`) are published in [`docs/takx_rans_tables.json`](takx_rans_tables.json) (SHA-256: `3d63d07019470646fd617daf16174aceff499a23698d7b79bb1b2e030c783e03`).

### 4.1 Modes 0, 1, and 2

- **Mode 0 (`AllZero`):** Sets `out[0..len-1] = 0`. Consumes 1 byte.
- **Mode 1 (`Constant`):** Requires at least 9 bytes total. Reads `v = i64(read_u64_le(data + 1))` and fills `out[0..len-1] = v`. Consumes 9 bytes.
- **Mode 2 (`GolombRice`):**
  - Byte `1`: `k` (`u8`, MUST be `<= 31`).
  - Remaining bytes via `FastBitReader`: for each `i = 0..len-1`, read unary quotient `q` as the count of `0`-bits terminated by a single `1`-bit (`q <= 4096` is valid; `q >= 4097` MUST be rejected), then read `k` remainder bits `rem`, reconstruct `u = (q << k) | rem`, and `out[i] = zigzag_decode(u)`.

### 4.2 Mode 3 (`Rans1Ctx`, Empirical 4-Way 8-Bit-Renorm rANS)

Constants: `kProbBits = 11`, `kProbScale = 2048`, `kRansL = 2^23`, `kNumSyms = 64`.

1. **Frequency table (`read_freq_table`):**
   - Read header byte `hdr`.
   - If `(hdr & 0x80) != 0`: single active symbol `s = hdr & 0x7F` (MUST be `< 64`) has `freq[s] = 2048`.
   - Else: `max_s = hdr` (MUST be `< 64`). Read `mask_bytes = (max_s + 8) / 8` bitmask bytes; symbol `s` (`0..max_s`) is active iff `(mask[s >> 3] & (1 << (s & 7))) != 0`. For each active `s` in ascending order, read varint `v` (`b0` if `< 128`, else `(b0 & 0x7F) | (b1 << 7)`) and set `freq[s] = v + 1`. Sum of all frequencies MUST equal `2048`.
2. **Stream header:**
   - `rans_bytes` (`u24 LE`), followed by 4 initial lane states `state[0..3]` (`4 × u32 LE`, each MUST be `>= 2^23`).
   - `rans_payload`: `rans_bytes` bytes (forward-read byte stream).
   - `extra_payload`: remaining bytes to end of block (`FastBitReader`).
3. **rANS step (`rans_get(st)`):**
   - Look up `slot = st & 2047` -> `(sym, freq, bias = slot - cdf[sym])`.
   - `st = freq * (st >> 11) + bias`.
   - `while (st < 2^23)`: pop next byte `b` from `rans_payload` (underrun MUST fail) and set `st = (st << 8) | b`.
4. **Lane layout (contiguous quarters) & 64-symbol token decode:**
   - `base_len = len / 4`, `rem = len - 4 * base_len`.
   - For `k = 0..base_len-1`, for `l = 0..3`: decode `sym = rans_get(state[l])`, read `nb = kExtraBitsTable[sym]` bits into `ex`, write `out[l * base_len + k] = zigzag_decode(decode_token(sym, ex))`.
   - For `r = 0..rem-1`: decode from `state[3]` into `out[4 * base_len + r]`.
   - Token mapping:
     - `sym in 0..31`: `nb = 0`, `u = sym`.
     - `sym in 32..59`: `idx = sym - 32`, `nb = 4 + (idx >> 1)`, `u = ((2 | (idx & 1)) << nb) | ex`.
     - `sym = 60, 61, 62, 63`: `nb = 24, 32, 40, 64` respectively, `u = ex`.

### 4.3 Mode 4 (`ParametricGgdRans`, Legacy v2 4-Way 8-Bit-Renorm rANS)

Constants: `kParamProbBits = 12`, `kParamProbScale = 4096`, `kRansL = 2^23`, `kParamSyms = 45`.

1. **Header:**
   - `flags` (`u8`): `shape = flags & 3` (`0..3`), `seg_idx = (flags >> 2) & 3`, `mod_mode = (flags >> 4) & 3` (MUST be `<= 2`), bits `6..7` MUST be `0`.
   - If `mod_mode == 2`: require `parent_res != nullptr`; read `par_gain` (`u8`, MUST be `!= 0`).
   - `meta_bytes` (`u16 LE`), followed by `meta_bytes` bytes of segment scale trajectory.
2. **Segment scale trajectory (`seg_shift = 5 + seg_idx`, `seg_len = 1 << seg_shift` in `{32, 64, 128, 256}`):**
   - `num_segs = (len + seg_len - 1) >> seg_shift`.
   - Via `FastBitReader`: `cur_scale = read_bits(7)` (MUST be `<= 115`), `seg_scale[0] = cur_scale`.
   - For `b = 1..num_segs-1`:
     - `1`: stay (`delta = 0`).
     - `01` + `neg (1 bit)`: `delta = neg ? -1 : +1`.
     - `001` + `neg (1 bit)`: `delta = neg ? -2 : +2`.
     - `0001` + `sub (2 bits)`: `mag = 3 + (sub & 1)`, `delta = (sub & 2) ? -mag : +mag`.
     - `0000` + `s (7 bits)`: absolute reset `cur_scale = s`.
     - After each step, `cur_scale` MUST be in `[0, 115]`.
     - `seg_scale[b] = cur_scale`.
3. **rANS header and streams:**
   - `rans_bytes` (`u24 LE`), `state[0..3]` (`4 × u32 LE`, each `>= 2^23`), `rans_payload[rans_bytes]`, `extra_payload` (remaining bytes, `FastBitReader`).
4. **Precomputed frequency tables (`kParamGgdFreqs[shape][lut_idx][sym]` in [`docs/takx_rans_tables.json`](takx_rans_tables.json)):**
   - The table is indexed by `[shape][lut_idx]` (`shape in 0..3`, `lut_idx in 0..15`), each row having 45 symbol frequencies.
   - **Normative frozen-table quirk:** 63 of the 64 rows sum to `4096`. Row `(shape = 3, lut_idx = 15)` sums to `4076`. For row `(3, 15)`, slots `4076..4095` decode to the triple `(sym = 0, freq = 1, bias = 0)`; no valid encoder output can reach slots `4076..4095`. Independent decoders MUST load `kParamGgdFreqs` verbatim (without renormalizing row `(3, 15)`).
5. **Scale-to-`(kb, lut_idx)` and modulation:**
   - `scale_to_kb_lut(scale)`: if `scale < 16`: `kb = 0, lut_idx = scale`; else `kb = (scale - 12) >> 2, lut_idx = 12 + ((scale - 12) & 3)`.
   - Let `base_scale = seg_scale[idx >> seg_shift]`.
   - `mod_mode == 0`: `scale = base_scale`.
   - `mod_mode == 1`: per-lane `prev_q[l]` initialized to `8`; if `prev_q[l] >= 22`, `scale = min(115, base_scale + 1)`; else if `prev_q[l] <= 2 && base_scale >= 4`, `scale = max(0, base_scale - 1)`; else `scale = base_scale`. After decoding quotient `q`, update `prev_q[l] = (prev_q[l] + min(q, 1024) + 1) >> 1`.
   - `mod_mode == 2`: `u_p(j) = min(zigzag_encode(parent_res[clamp(j, 0, len-1)]), 2^36)`, `env_q4 = (u_p(idx-1) + 2*u_p(idx) + u_p(idx+1)) << 2`, `scaled_pe = (env_q4 * par_gain + 32) >> 6`. Let `(base_kb, base_lut) = scale_to_kb_lut(base_scale)` and `ref_q4 = kBaseMuQ4[base_lut] << min(base_kb, 30)` using `kBaseMuQ4[16] = {3, 6, 9, 13, 18, 26, 34, 46, 59, 76, 96, 112, 128, 152, 181, 215}`:
     - `scaled_pe > 2 * ref_q4`: `delta = +2`; else `> ref_q4 + (ref_q4 >> 1)`: `delta = +1`; else `2 * scaled_pe < ref_q4 && base_scale >= 4`: `delta = -1`; else `delta = 0`.
     - `scale = clamp(base_scale + delta, 0, 115)`.
6. **Lane layout (contiguous quarters) & 45-symbol decode:**
   - Same quarter-block lane ordering as Mode 3 (`out[l * base_len + k]`, tail in lane 3).
   - `rans_get(st, lut_idx)`: 12-bit lookup `dec_slots[shape][lut_idx][st & 4095]` -> `(sym, freq, bias)`, `st = freq * (st >> 12) + bias`, 8-bit renorm while `st < 2^23`.
   - Quotient `q`: `sym < 32 -> sym`; `32 <= sym < 44 -> tidx = sym - 32, nb = 4 + (tidx >> 1), q = ((2 | (tidx & 1)) << nb) | read_bits(nb)`; `sym == 44 -> bw = read_bits(6) + 1, q = read_bits(bw)`.
   - `lo = (kb > 0) ? read_bits(kb) : 0`; `out[idx] = zigzag_decode((q << kb) | lo)`.

### 4.4 Mode 5 (`FastRans16`, Default v2.1 4-Way 16-Bit-Renorm Mag+Sign rANS)

Constants: `kFastProbBits = 11`, `kFastProbScale = 2048`, `kRans16L = 2^16 = 65536`, `kFastSyms = 25`.

1. **Header:**
   - `flags` (`u8`): `shape = flags & 7` (`0..7`), `seg_idx = (flags >> 3) & 3`, `mod_mode = (flags >> 5) & 3` (MUST be `<= 2`), bit `7` MUST be `0`.
   - If `mod_mode == 2`: require `parent_res != nullptr`; read `par_gain` (`u8`, MUST be `!= 0`).
   - `meta_bytes` (`u16 LE`), followed by `meta_bytes` bytes of segment scale trajectory.
2. **Segment scale trajectory (`seg_shift = 4 + seg_idx`, `seg_len = 1 << seg_shift` in `{16, 32, 64, 128}`):**
   - `num_segs = (len + seg_len - 1) >> seg_shift`.
   - Via `FastBitReader`: `cur_scale = read_bits(8)`, `seg_scale[0] = cur_scale`.
   - For `b = 1..num_segs-1`:
     - `1`: stay (`delta = 0`).
     - `01` + `neg (1 bit)`: `delta = neg ? -1 : +1`.
     - `001` + `neg (1 bit)`: `delta = neg ? -2 : +2`.
     - `0001` + `neg (1 bit)` + `sub (2 bits)`: `mag = 3 + sub` (`3..6`), `delta = neg ? -mag : +mag`.
     - `0000` + `s (8 bits)`: absolute reset `cur_scale = s`.
     - After each step, `cur_scale` MUST be in `[0, 255]`.
     - `seg_scale[b] = cur_scale`.
3. **rANS header and streams:**
   - `rans_words` (`u24 LE`): number of **16-bit LE words** (`rans_bytes = rans_words * 2`).
   - `state[0..3]` (`4 × u32 LE`, each MUST be `>= 65536`).
   - `rans_payload`: `rans_words` little-endian `u16` words (`rans_bytes` bytes).
   - `extra_payload`: remaining bytes (`FastBitReader`).
4. **Precomputed frequency tables (`kFastGgdFreqs[shape][lut_idx][sym]` in [`docs/takx_rans_tables.json`](takx_rans_tables.json)):**
   - Indexed by `[shape][lut_idx]` (`shape in 0..7`, `lut_idx in 0..23`), each row having 25 symbol frequencies summing strictly to `2048` with every frequency `>= 1`.
5. **Scale-to-`(kb, lut_idx)` and modulation:**
   - `scale_to_kb_lut(scale)`: if `scale < 16`: `kb = 0, lut_idx = scale`; else `kb = 1 + ((scale - 16) >> 3), lut_idx = 16 + ((scale - 16) & 7)`.
   - Let `base_scale = seg_scale[i >> seg_shift]`.
   - `mod_mode == 0`: `scale = base_scale`.
   - `mod_mode == 1`: per-lane `lane_ema[0..3]` initialized to `4`. Thresholds on `lane_ema[i & 3]`:
     - `>= 12`: `scale = min(255, base_scale + 3)`
     - `>= 8`: `scale = min(255, base_scale + 2)`
     - `>= 6`: `scale = min(255, base_scale + 1)`
     - `<= 1 && base_scale >= 8`: `scale = max(0, base_scale - 2)`
     - `<= 2 && base_scale >= 6`: `scale = max(0, base_scale - 1)`
     - else `scale = base_scale`.
     - Update after decoding `q`: `lane_ema[l] = (lane_ema[l] + min(q, 512) + 1) >> 1`.
   - `mod_mode == 2`: `abs_p(j) = min(|parent_res[clamp(j, 0, len-1)]|, 2^36)`, `env_q4 = (abs_p(i-1) + 2*abs_p(i) + abs_p(i+1)) << 2`, `sp = (env_q4 * par_gain + 32) >> 6`. Let `(base_kb, base_lut) = scale_to_kb_lut(base_scale)` and `ref_q4 = (base_scale < 16) ? kBaseMuQ4[base_scale] : (kBaseMuQ4[base_lut] << min(base_kb, 30))` using `kBaseMuQ4[24] = {1, 1, 2, 4, 5, 8, 11, 15, 19, 24, 30, 36, 44, 52, 62, 73, 40, 44, 48, 52, 57, 62, 67, 73}`:
     - `sp > 2 * ref_q4`: `+4`; else `> ref_q4 + (ref_q4 >> 1)`: `+2`; else `> ref_q4 + (ref_q4 >> 2)`: `+1`;
     - else `4 * sp < ref_q4 && base_scale >= 8`: `-3`; else `2 * sp < ref_q4 && base_scale >= 6`: `-2`; else `3 * sp < 2 * ref_q4 && base_scale >= 4`: `-1`; else `0`.
     - `scale = clamp(base_scale + delta, 0, 255)`.
6. **Lane layout (sample-interleaved `lane = i & 3`) & Mag+Sign decode:**
   - **Critical difference from Modes 3–4:** Sample `i` (`0..len-1`) is decoded from `state[i & 3]`.
   - Single-step 16-bit-renorm rANS decode using `dec_slots[shape][lut_idx]`:
     ```text
     (sym, freq, bias) = dec_slots[shape][lut_idx][st & 2047]
     st = freq * (st >> 11) + bias
     if st < 65536:
         word = read_u16_le(rans_payload)   // underrun MUST fail
         st = (st << 16) | word
     ```
   - Quotient `q` and Mag+Sign reconstruction:
     - `sym < 16`: `q = sym`.
     - `16 <= sym < 24`: `tidx = sym - 16`, `nb = 3 + (tidx >> 1)`, `q = ((2 | (tidx & 1)) << nb) | read_bits(nb)`.
     - `sym == 24`: `bw = read_bits(6) + 1`, `q = read_bits(bw)`.
     - `lo = (kb > 0) ? read_bits(kb) : 0`; `mag = (q << kb) | lo`.
     - `neg = (mag != 0) ? read_bits(1) : 0`.
     - `out[i] = i64((mag ^ (0 - neg)) + neg)`.

---

## 5. Bit-Exact IEEE-754 Float Frames

Both `Float32` and `Float64` preserve every IEEE-754 bit pattern identically — including `-0.0`, subnormals, `±Inf`, signaling/quiet NaN payloads, and values exceeding `±1.0`.

**Floating-point arithmetic conventions:**
- All IEEE-754 operations (`double(q) * inv_scale` and narrowing `float(double(q) * inv_scale)`) MUST use IEEE-754 round-to-nearest-even (RNE) without fast-math or fused contraction.
- Modular bit-pattern reconstruction uses `u32(i32(x)) = x mod 2^32` for `Float32` and `u64(x) = x mod 2^64` for `Float64`, with wrapping unsigned addition `(rbits + (d_sh << mant_tz)) mod 2^32` (or `mod 2^64`).
- Unused trailing bytes after `mode == 0x00` or after the final channel's layer are not emitted by the encoder and are ignored by conforming decoders.

### 5.1 `Float32` Frame (`decode_float32_frame`)

- Byte `0`: `mode`:
  - `0x00`: All samples across all channels are `+0.0` (`0x00000000`). Canonical payload length is 1 byte (any trailing bytes ignored).
  - `0x02`: Exponent-conditioned mantissa tail + rANS quotient. Any other mode byte MUST be rejected.
- Byte `1`: `exp_shift` (`i8`, MUST be in `[-64, +64]`).
- Bytes `2..5`: `int_len` (`u32 LE`), followed by `int_len` bytes decoded by `decode_int_frame` into `q_planar[0..C-1][0..N-1]`.
- Let `inv_scale = ldexp(1.0, -exp_shift)` and `implied_ref_exp = 127 + (23 - exp_shift)`.
- For each channel `ch = 0..C-1`:
  - Read `mant_tz` (`u8`, MUST be `<= 24`).
  - If `mant_tz == 24` (zero mantissa error):
    - For `i = 0..N-1`: `out_bits[ch][i] = bit_cast<u32>(float(double(q_planar[ch][i]) * inv_scale))`.
  - Else (`0 <= mant_tz <= 23`):
    - Read `tail_len` (`u32 LE`) + `tail_bytes[tail_len]` (`FastBitReader` `tbr`).
    - Read `hi_len` (`u32 LE`) + `hi_bytes[hi_len]` decoded via `decode_residuals` into `hi_buf[0..N-1]`.
    - For `i = 0..N-1`:
      ```text
      q = q_planar[ch][i]
      rbits = bit_cast<u32>(float(double(q) * inv_scale))
      ki = (q == 0) ? 0 : clamp(implied_ref_exp - int((rbits >> 23) & 0xFF) - int(mant_tz), 0, 23)
      lo = (ki > 0) ? u32(tbr.read_bits(ki)) : 0
      d_sh = ((u32(i32(hi_buf[i])) << ki) | lo) mod 2^32
      out_bits[ch][i] = (rbits + (d_sh << mant_tz)) mod 2^32
      ```

### 5.2 `Float64` Frame (`decode_float64_frame`)

Identical structure to `Float32`, with the following exact constants:
- `mode`: `0x00` (all `+0.0`, `0x0000000000000000`; canonical length 1 byte) or `0x01` (any other mode MUST be rejected).
- `exp_shift` (`i8`): MUST be in `[-80, +80]`.
- `implied_ref_exp = 1023 + (27 - exp_shift)`.
- `mant_tz`: MUST be `<= 53` (`53` = zero mantissa error).
- Per-sample reconstruction when `mant_tz < 53`:
  ```text
  q = q_planar[ch][i]
  rbits = bit_cast<u64>(double(q) * inv_scale)
  ki = (q == 0) ? 0 : clamp(25 + (implied_ref_exp - int((rbits >> 52) & 0x7FF)) - int(mant_tz), 0, 52)
  lo = (ki > 0) ? tbr.read_bits(ki) : 0
  d_sh = ((u64(hi_buf[i]) << ki) | lo) mod 2^64
  out_bits[ch][i] = (rbits + (d_sh << mant_tz)) mod 2^64
  ```

---

## 6. Hybrid Lossless Correction Sidecar (`TKXC`)

When a stream is encoded with `-lossy<0..5> -c`, a paired `.takxc` file stores modular per-frame deltas that restore the exact original lossless PCM (and original RIFF/RF64 file when `ExactFile` is set).

### 6.1 Container Layout, Chunk Order, and Caps

A `.takxc` file consists of:
1. A fixed 62-byte `CorrHeader`.
2. Zero or more typed chunks using the same 13-byte generic chunk envelope as §2.2:
   - Permitted chunk types: `WaveMeta` (`0x01`), `SeekTable` (`0x02`), `TagMeta` (`0x03`), and `CorrFrame` (`0x11`).
   - Any other non-`0xFF` chunk type (including `AudioFrame` `0x10`) MUST be rejected during both sequential decode and `--seek`.
   - Safety caps: `WaveMeta <= 256 MiB`, all other chunks (`CorrFrame`, `SeekTable`, `TagMeta`) `<= 64 MiB`.
   - Canonical encoder order: optional `WaveMeta` (`0x01`) preceding the first `CorrFrame`, `CorrFrame` (`0x11`) chunks in exact 1-to-1 `(start_sample, n_samples)` correspondence with `.takx` `AudioFrame` chunks, optional `SeekTable` (`0x02`), terminated by `CorrFooter` (`0xFF`).
   - **Exact-file restoration precedence & later metadata:** When a `.takxc` sidecar is attached, `CorrHeader.Flags & ExactFile` is set, and a valid leading `WaveMeta` chunk precedes the first `CorrFrame` (last leading `WaveMeta` wins; `head_len == 0` is valid), `.takxc`'s `WaveMeta` is used for original RIFF/RF64 reconstruction; if `.takxc` carries no leading `WaveMeta` (or its `ExactFile` flag is clear), the decoder falls back to `.takx`'s leading `WaveMeta` when `.takx` `ExactFile` is set. On full sequential decode, any `WaveMeta`, `TagMeta`, or `SeekTable` chunk appearing after the first `CorrFrame` (or before `CorrFooter`) MUST pass both CRC-32 and payload validation.
3. A fixed 65-byte `CorrFooter` (`0xFF`) terminating the stream. Trailing bytes after `CorrFooter` are not emitted by encoders and are ignored on sequential decode; seekable `--seek` reads `CorrFooter` from the final 65 bytes of the `.takxc` file.

### 6.2 `CorrHeader` (62 Bytes)

| Offset | Size | Type | Field | Validation |
| :---: | :---: | :--- | :--- | :--- |
| `0` | 4 | bytes | `Magic` | MUST equal `"TKXC"`. |
| `4` | 1 | `u8` | `Version` | MUST equal `2`. |
| `5` | 1 | `u8` | `OrigFormat` | MUST be in `0..5` and MUST match `.takx` `SampleFormat`. |
| `6` | 1 | `u8` | `OrigBps` | MUST match `format_bits_per_sample(OrigFormat)`. |
| `7` | 1 | `u8` | `Flags` | Uses same bitmasks (`HasWaveMeta`, `HasSeekTable`, `ExactFile`). |
| `8` | 4 | `u32` | `SampleRate` | MUST be in `[1, 768000]` and MUST match `.takx` `SampleRate`. |
| `12` | 2 | `u16` | `Channels` | MUST be in `[1, 32]` and MUST match `.takx` `Channels`. |
| `14` | 8 | `u64` | `TotalSamples` | Advisory sample count (`0` allowed if writer could not seek back to patch; authoritative count is in `CorrFooter`). |
| `22` | 16 | bytes | `LossyMD5` | Advisory expected MD5 of paired `.takx` lossy PCM (`0` allowed if writer could not seek; authoritative digest is in `CorrFooter`). |
| `38` | 16 | bytes | `OrigMD5` | Advisory expected MD5 of restored lossless PCM (`0` allowed if writer could not seek; authoritative digest is in `CorrFooter`). |
| `54` | 4 | `u32` | `Reserved` | Zero-filled by encoder (`0`); ignored by decoders (covered by `HeaderCRC32`). |
| `58` | 4 | `u32` | `HeaderCRC32` | MUST equal `crc32_ieee(corr_hdr[0..57])`. |

### 6.3 `CorrFrame` (`ChunkType = 0x11`)

Chunk CRC-32 MUST be verified before inspecting payload fields. `PayloadLength` MUST satisfy `12 <= PayloadLength <= 64 MiB`. Payload begins with `start_sample` (`u64 LE`) and `n_samples` (`u32 LE`), which MUST match the corresponding `.takx` `AudioFrame`. The remaining bytes (`corr_body`) encode the modular difference `orig - lossy`:

- **Integer formats (`Int8..Int32`):** `corr_body` is a complete `decode_int_frame` payload (`diff[ch][i]`). Restore via `planar[ch][i] += diff[ch][i]`, then validate final format bounds (§3.5 Step D).
- **`Float32`:** For each channel `ch = 0..C-1`, `rlen` (`u32 LE`) + `rlen` bytes decoded by `decode_residuals` into `diff[0..N-1]`. Restore via `bits[ch][i] = (bits[ch][i] + u32(i32(diff[i]))) mod 2^32`.
- **`Float64`:** For each channel `ch = 0..C-1`, `rlen` (`u32 LE`) + `rlen` bytes decoded by `decode_residuals` into `diff[0..N-1]`. Restore via `bits[ch][i] = (bits[ch][i] + u64(diff[i])) mod 2^64`.

### 6.4 `CorrFooter` (65 Bytes, `ChunkType = 0xFF`)

| Offset | Size | Type | Field | Validation |
| :---: | :---: | :--- | :--- | :--- |
| `0` | 1 | `u8` | `Type` | MUST equal `0xFF`. |
| `1` | 8 | `u64` | `TotalSamples` | MUST match decoded sample count. |
| `9` | 8 | `u64` | `TotalFrames` | MUST match decoded frame count. |
| `17` | 8 | `u64` | `SeekTableOffset` | Byte offset of `.takxc` `SeekTable` chunk (`0` if absent). |
| `25` | 16 | bytes | `LossyMD5` | Authoritative MD5 of `.takx` lossy PCM; ALWAYS verified on full sequential hybrid decode regardless of `.takx` `HasMd5`. |
| `41` | 16 | bytes | `OrigMD5` | Authoritative MD5 of restored lossless PCM; ALWAYS verified on full sequential hybrid decode regardless of `.takx` `HasMd5`. |
| `57` | 4 | `u32` | `FooterCRC32` | MUST equal `crc32_ieee(corr_footer[0..56])`. |
| `61` | 4 | bytes | `FooterMagic` | MUST equal ASCII `"CXKT"`. |

---

## 7. Normative Decoder Pseudocode

**Memory bound:** Container chunk payloads are read incrementally in bounded 64 KiB slabs (never pre-allocating a declared chunk length before input bytes arrive). A sequential single-threaded decoder holds at most: one `AudioFrame` (`<= 64 MiB`), one `CorrFrame` (`<= 64 MiB`), up to two `WaveMeta` chunks (`<= 256 MiB` each when both `.takx` and `.takxc` carry leading `WaveMeta`), cumulative `TagMeta` entries (`<= 65,536` keys and `<= 64 MiB` total key+value bytes), and an optional in-memory `SeekTable` (`<= 64 MiB` encoded, expanding to at most `11,184,808 * 24 B` ≈ `268.4 MiB` in-memory `SeekEntry` structs when parsed). A parallel decoder allowing up to `M` frames in flight bounds in-flight frame memory to `O(M * max_frame_chunk_size)` (`M = 2 * threads` in the reference implementation).

```text
function decode_takx(stream, corr_stream = null, seek_range = null):
    hdr = parse_and_verify_header(read_exact(stream, 34))
    if corr_stream != null:
        chdr = parse_and_verify_corr_header(read_exact(corr_stream, 62))
        require(chdr.format == hdr.format and chdr.channels == hdr.channels and chdr.sr == hdr.sr)

    if seek_range != null and is_seekable(stream):
        return decode_takx_seek(stream, hdr, corr_stream, chdr, seek_range)   // per §2.5

    if corr_stream != null:
        corr_wave_meta = consume_leading_corr_wavemeta(corr_stream)          // type 0x01 only

    expected_sample = 0; decoded_frames = 0
    md5_main = MD5(); md5_restored = MD5()
    saw_footer = false

    loop:
        ctype = read_u8_or_eof(stream)
        if ctype == EOF: break
        if ctype == 0xFF:
            footer = parse_and_verify_footer(0xFF || read_exact(stream, 48))
            saw_footer = true
            break
        plen = read_u64_le(stream)
        require(plen <= (ctype == 0x01 ? 256 MiB : 64 MiB))
        payload = read_exact(stream, plen)
        crc = read_u32_le(stream)
        require(crc32_chunk(ctype, plen, payload) == crc)   // CRC verified BEFORE header checks

        if ctype == 0x01: parse_wave_meta(payload)          // overflow-free check; used if before 1st frame
        else if ctype == 0x03: parse_tags(payload)
        else if ctype == 0x02: parse_seek_table(payload)
        else if ctype == 0x10:
            require(plen >= 12)
            f_start = read_u64_le(payload[0..7])
            f_n     = read_u32_le(payload[8..11])
            require(1 <= f_n <= 65536 and f_start == expected_sample)
            expected_sample += f_n; decoded_frames += 1

            frame_samples = decode_format_frame(hdr.format, payload[12..], hdr.channels, f_n)
            lossy_pcm = pack_pcm(frame_samples, hdr.format)
            if corr_stream != null:
                corr_payload = read_aligned_corr_frame(corr_stream, f_start, f_n)
                apply_correction(hdr.format, corr_payload[12..], hdr.channels, f_n, frame_samples)
                final_pcm = pack_pcm(frame_samples, hdr.format)
                md5_main.update(lossy_pcm); md5_restored.update(final_pcm)
            else:
                final_pcm = lossy_pcm
                if hdr.has_md5: md5_main.update(final_pcm)
            emit_pcm(final_pcm)
        else:
            reject("unknown container chunk type")

    require(saw_footer)
    require(expected_sample == footer.total_samples and decoded_frames == footer.total_frames)

    if corr_stream != null:
        cfooter = read_until_corr_footer(corr_stream)       // rejects unknown chunk types & bad CRCs
        require(cfooter.total_samples == expected_sample and cfooter.total_frames == decoded_frames)
        main_digest = md5_main.finalize()
        if hdr.has_md5: require(main_digest == footer.md5)
        require(main_digest == cfooter.lossy_md5)
        require(md5_restored.finalize() == cfooter.orig_md5)
    else if hdr.has_md5:
        require(md5_main.finalize() == footer.md5)
```

---

## 8. Mandatory Rejection Rules (Numbered Conformance Checklist)

A conforming decoder MUST reject (returning an error without reading out of bounds or silently producing corrupted PCM) every condition below. Rule IDs (`R8.1`–`R8.96`) are referenced directly by `tests/conformance/manifest.json` and `tests/reference_decoder.py`.

### 8.0 Normative Check Precedence

When multiple defects coexist in a single stream, decoders MUST evaluate container and frame checks in this outer-to-inner order so corrupt framing is rejected before interpreting inner payloads:

1. **Stream header (`R8.1`–`R8.10`)**: length (`34` B), magic (`TKX2`), `HeaderCRC32`, version (`2`), reserved flags, `SampleFormat`/`BitsPerSample`/`Channels`/`SampleRate`/`LossyQuality`.
2. **Paired sidecar header (`R8.82`–`R8.85`)**: length (`62` B), magic (`TKXC`), `HeaderCRC32`, version/parameters, and parameter agreement with `.takx`.
3. **Random-access seek framing (`R8.28`, `R8.27`)** when `--seek` is active: file length `>= 83` B, valid `StreamFooter`, then `range_end >= range_start`.
4. **Chunk envelope (`R8.11`–`R8.14`, `R8.87`)**: read `ChunkType` + `PayloadLength`, enforce per-type safety cap (`256 MiB` for `0x01`, `64 MiB` otherwise) before allocation, read payload + `ChunkCRC32`, verify `ChunkCRC32` before inspecting payload contents, then reject unknown chunk types (`R8.14` / `R8.87`).
5. **Chunk payload & frame body (`R8.15`–`R8.20`, `R8.33`–`R8.81`, `R8.86`, `R8.88`–`R8.90`)**: metadata structure, frame `PayloadLength >= 12`, `n_samples`, contiguity, integer/float/residual decoding, `2^42` intermediate bound (`R8.65`), and integer PCM range (`R8.66` / `R8.96`).
6. **Footer & whole-stream integrity (`R8.21`–`R8.26`, `R8.91`–`R8.95`)**: footer presence (`49` B / `65` B), magic (`2XKT` / `CXKT`), `FooterCRC32`, `TotalSamples` and `TotalFrames`, and PCM MD5 digests (`StreamFooter.MD5`, `CorrFooter.LossyMD5`, `CorrFooter.OrigMD5`).

### 8.1 Stream Header (`TKX2`)
- **R8.1:** Truncated stream header (`< 34` bytes).
- **R8.2:** `Magic != "TKX2"` (including `"TKX1"`).
- **R8.3:** `HeaderCRC32` mismatch.
- **R8.4:** `Version != 2`.
- **R8.5:** Reserved header flag bits set (`Flags & 0xC0 != 0`).
- **R8.6:** `SampleFormat > 5`.
- **R8.7:** `BitsPerSample` does not match `SampleFormat`.
- **R8.8:** `Channels == 0` or `Channels > 32`.
- **R8.9:** `SampleRate == 0` or `SampleRate > 768000`.
- **R8.10:** `LossyQuality > 5` when `Lossy` flag (`0x20`) is set.

### 8.2 Container, Metadata, and Footer (`TKX2`)
- **R8.11:** Truncated chunk length, body, or CRC-32.
- **R8.12:** Chunk `PayloadLength` exceeds per-type safety cap (`> 256 MiB` for `WaveMeta`, `> 64 MiB` for `SeekTable`, `TagMeta`, `AudioFrame`, or unknown type).
- **R8.13:** Chunk `ChunkCRC32` mismatch (checked before frame header fields on `AudioFrame`).
- **R8.14:** Unknown container chunk type in `.takx` (anything outside `{0x01, 0x02, 0x03, 0x10, 0xFF}`, including `0x11`).
- **R8.15:** `WaveMeta` payload `< 16` bytes, or `head_len > PayloadLength - 16`, or `tail_len != PayloadLength - 16 - head_len` (including 64-bit wrap inputs such as `head_len = 4096, tail_len = 2^64 - 4096`).
- **R8.16:** `TagMeta` truncated header/entry, `count > 65536`, `key_len == 0`, `key_len > 1 MiB`, `val_len > 16 MiB`, entry length overrun, or trailing bytes inside `TagMeta`.
- **R8.17:** `SeekTable` truncated (`< 4` bytes), `count == 0` with `PayloadLength != 4`, `count > 11,184,808`, or `count >= 1` with `PayloadLength != 12 + 6 * count`.
- **R8.18:** `AudioFrame` `PayloadLength < 12`.
- **R8.19:** `AudioFrame` `n_samples == 0` or `n_samples > 65536`.
- **R8.20:** Non-contiguous `AudioFrame.start_sample != expected_next_sample`.
- **R8.21:** Missing or truncated `StreamFooter` (`< 49` bytes).
- **R8.22:** `StreamFooter.FooterMagic != "2XKT"`.
- **R8.23:** `StreamFooter.FooterCRC32` mismatch.
- **R8.24:** `StreamFooter.TotalSamples != decoded_samples`.
- **R8.25:** `StreamFooter.TotalFrames != decoded_frames`.
- **R8.26:** PCM MD5 mismatch vs `StreamFooter.MD5` when `HasMd5` is set.

### 8.3 Random-Access Range Decode (`--seek`)
- **R8.27:** `range_end < range_start`.
- **R8.28:** Seekable file missing/truncated footer (`< 83` bytes) or invalid footer.
- **R8.29:** Unknown chunk type, oversized chunk, or bad chunk CRC encountered while scanning during `--seek`.
- **R8.30:** First decoded frame starts after `range_start` (`f_start > range_start`, e.g., bad SeekTable offset).
- **R8.31:** Non-contiguous frame inside seek range (`f_start != expected_next_sample`).
- **R8.32:** Stream ends before `want_samples` samples are produced (`decoded_samples != want_samples`).

### 8.4 Integer Frame Header, Decorrelation, and Predictors (§3)
- **R8.33:** Truncated integer frame header (`< 3` bytes).
- **R8.34:** `hdr0` reserved bit set (`hdr0 & 0x80 != 0`).
- **R8.35:** `frame_diff == 3`.
- **R8.36:** `decorr_type > 7`.
- **R8.37:** Stereo-only `decorr_type` (`1, 2, 3, 5, 6, 7`) on `Channels != 2`.
- **R8.38:** Truncated `DecorrEdge` record or tap data.
- **R8.39:** `DecorrEdge` invalid topology (`parent >= C`, `child >= C`, or `parent == child`).
- **R8.40:** `DecorrEdge` `delay` outside `[-12, +12]`.
- **R8.41:** `DecorrEdge` `n_taps` not in `{0, 1, 3, 5, 9, 15, 23, 31}`.
- **R8.42:** Mode `4` `n_edges >= C`, Mode `5` `n_edges != 1`, Mode `6` `n_edges != 3`, or Mode `7` `n_edges` outside `[2, 8]`.
- **R8.43:** Mode `7` edge with `parent != 0` or `child != 1`.
- **R8.44:** Mode `4` duplicate `child`, cycle in forest edges, or non-topological edge ordering.
- **R8.45:** `post_fir_flag > 1` or truncated `post_fir_flag`.
- **R8.46:** Truncated channel header or `nlms_hdr`.
- **R8.47:** Legacy `nlms_shift > 24`.
- **R8.48:** Extended `nlms_hdr` reserved bits set (`nlms_hdr & 0x70 != 0`).
- **R8.49:** Huber-NLMS `n_stages > 4` or truncated stage headers.
- **R8.50:** Huber-NLMS stage `shift_s` outside `[-8, +24]`.
- **R8.51:** `RangeClamp` `ctype > 2`, truncated bounds, or `lo > hi`.
- **R8.52:** Multi-subframe `n_sf < 2` or `n_sf > 16`, or truncated subframe lengths.
- **R8.53:** Subframe length `sl[i] == 0` or running sum `>= N`.
- **R8.54:** `sf_flags` reserved bit set (`sf_flags & 0x80 != 0`).
- **R8.55:** `has_dsh == 1` with `dshift == 0` or `dshift > 12`.
- **R8.56:** Dense LPC order `P > 252` or `P > pos + len`.
- **R8.57:** Direct LPC or PARCOR `nbytes > 1024`, or truncated packed LPC buffer.
- **R8.58:** Direct LPC group `code > 19` or tap magnitude `> 524287` (e.g., `-524288`).
- **R8.59:** PARCOR group `code > max_code` (`7` or `11`), or `|q[m]| > parcor_code_limit(m, grid_mode)`.
- **R8.60:** Levinson-Durbin expansion intermediate `|a[k]| > 2^48`.
- **R8.61:** LTP `pitch_lag < 32`, `pitch_lag > 2048`, or `pitch_lag + 1 >= len`.
- **R8.62:** Sparse LPC `k_sparse == 0` or `k_sparse > 8`, or any `sp_lag == 0` or `sp_lag > 512`.
- **R8.63:** Truncated channel `res_len` or residual payload (`res_len > remaining`, including 32-bit wrap values).
- **R8.64:** Cross-channel legacy NLMS (`nlms_mode == 3`) or cross-channel Huber-NLMS (`tap_code in {6, 7}`) on a channel with no parent or an `all_zero` parent.
- **R8.65:** Any decoded residual or intermediate sample (after NLMS, Huber-NLMS, post-FIR, sparse LPC, LTP, dense LPC, `pre_diff`, `extra_wb`, decorrelation, `frame_diff`, or `common_wb`) exceeding `|v| > 2^42` (including `INT64_MIN`).
- **R8.66:** Final reconstructed integer sample outside its format range (`Int8`, `Int16`, `Int24`, or `Int32`).

### 8.5 Residual Entropy Coding (§4)
- **R8.67:** Empty residual payload or unknown `ResidualMode > 5`.
- **R8.68:** Mode 1 (`Constant`) payload `< 9` bytes.
- **R8.69:** Mode 2 (`GolombRice`) truncated header, `k > 31`, unary quotient `q >= 4097`, or truncated bit stream.
- **R8.70:** Mode 3 (`Rans1Ctx`) single-symbol index `>= 64`, `max_s >= 64`, truncated frequency table, or frequency sum `!= 2048`.
- **R8.71:** Mode 3, 4, or 5 initial rANS state `< kRansL` (`< 2^23` for Modes 3–4; `< 65536` for Mode 5).
- **R8.72:** Mode 4 reserved flag bits set (`flags & 0xC0 != 0`) or `mod_mode == 3`.
- **R8.73:** Mode 5 reserved flag bit set (`flags & 0x80 != 0`) or `mod_mode == 3`.
- **R8.74:** Mode 4 or 5 cross-channel modulation (`mod_mode == 2`) without a non-zero parent channel, or `par_gain == 0`.
- **R8.75:** Mode 4 initial or stepped segment scale outside `[0, 115]`; Mode 5 stepped segment scale outside `[0, 255]`.
- **R8.76:** Mode 3, 4, or 5 truncated header, rANS payload underrun, or extra-bitstream truncation.

### 8.6 IEEE-754 Float Frames (§5)
- **R8.77:** Empty float frame or unknown mode (`Float32` mode not in `{0x00, 0x02}`; `Float64` mode not in `{0x00, 0x01}`).
- **R8.78:** `exp_shift` out of range (`Float32`: outside `[-64, +64]`; `Float64`: outside `[-80, +80]`).
- **R8.79:** Truncated float header or truncated integer core layer (`int_len > remaining`).
- **R8.80:** `mant_tz` out of range (`Float32`: `> 24`; `Float64`: `> 53`) or truncated `mant_tz`.
- **R8.81:** Truncated mantissa tail (`tail_len > remaining`, or `tbr` underrun) or truncated `hi` residual layer (`hi_len > remaining`).

### 8.7 Hybrid Lossless Correction Sidecar (`TKXC`, §6)
- **R8.82:** Truncated `CorrHeader` (`< 62` bytes) or `Magic != "TKXC"`.
- **R8.83:** `CorrHeader` `HeaderCRC32` mismatch.
- **R8.84:** `CorrHeader` `Version != 2`, `OrigFormat > 5`, mismatched `OrigBps`, `Channels` outside `1..32`, or `SampleRate` outside `1..768000`.
- **R8.85:** `CorrHeader` audio parameters (`OrigFormat`, `Channels`, `SampleRate`) do not match paired `.takx`.
- **R8.86:** `.takxc` `WaveMeta` malformed (`< 16` bytes, `> 256 MiB`, bad CRC, or overflow-free `head_len`/`tail_len` check fails).
- **R8.87:** `.takxc` unknown chunk type (outside `{0x01, 0x02, 0x03, 0x11, 0xFF}`, including `0x10`), oversized chunk (`> 256 MiB` for `0x01`, `> 64 MiB` otherwise), or bad chunk CRC-32 (including during `--seek`).
- **R8.88:** `.takxc` `CorrFrame` `PayloadLength < 12`, or truncated before matching `.takx` frame.
- **R8.89:** `.takxc` `CorrFrame` `start_sample` or `n_samples` mismatch vs paired `.takx` `AudioFrame`.
- **R8.90:** `.takxc` `Float32`/`Float64` correction channel truncated (`rlen > remaining`).
- **R8.91:** `.takxc` missing or truncated `CorrFooter` (`< 65` bytes).
- **R8.92:** `CorrFooter` `FooterMagic != "CXKT"` or `FooterCRC32` mismatch.
- **R8.93:** `CorrFooter` `TotalSamples` or `TotalFrames` mismatch vs decoded counts.
- **R8.94:** `CorrFooter.LossyMD5` mismatch vs computed `.takx` lossy PCM MD5 (wrong sidecar paired; checked regardless of `.takx` `HasMd5`).
- **R8.95:** `CorrFooter.OrigMD5` mismatch vs computed restored lossless PCM MD5 (checked regardless of `.takx` `HasMd5`).
- **R8.96:** Restored hybrid integer sample exceeds format range (`Int8..Int32`).
