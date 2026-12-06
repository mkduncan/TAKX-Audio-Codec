# TAK-X Bitstream Format Specification (TKX2 / v2.1)

**Status:** Normative specification for container version `2` (`"TKX2"`, TAK-X v2 and v2.1 extensions) and hybrid lossless correction sidecar (`"TKXC"`).  
**Reference implementation:** [`include/takx/takx_codec.hpp`](../include/takx/takx_codec.hpp), [`include/takx/takx_rans.hpp`](../include/takx/takx_rans.hpp), [`include/takx/takx_rans_tables.hpp`](../include/takx/takx_rans_tables.hpp), [`src/takx/takx_codec.cpp`](../src/takx/takx_codec.cpp), and [`src/takx/takx_*.cpp`](../src/takx/).  
**Conformance suite:** [`tests/conformance/`](../tests/conformance/) and [`tests/test_conformance.py`](../tests/test_conformance.py).

This specification defines the exact container layout, bitstream syntax, integer arithmetic, entropy coding, and error-rejection rules required to implement an independent, bit-exact TAK-X decoder. Every constant and edge condition below matches the shipped decoder verbatim. Where a frozen table or API behavior has a historical quirk, this document specifies the actual decoder behavior rather than an idealized version.

---

## 1. Conventions and Primitive Operations

### 1.1 Byte Order and Integer Arithmetic

- **Byte order:** All multi-byte fields (`u16`, `i16`, `u24`, `u32`, `i32`, `u64`, `i64`) are little-endian (LSB first).
- **Signed integers:** Two's-complement representation.
- **Arithmetic right shift (`>>`):** For signed `x` and `k >= 0`, `x >> k` denotes floor division `floor(x / 2^k)` (two's-complement arithmetic right shift, as defined by C++20).
- **Integer left shift (`<<`):** Performed in unsigned 64-bit modular arithmetic and converted back to signed `i64` only after verifying range bounds.
- **Safety bound:** `kSampleSafetyLimit = 2^42 = 4,398,046,511,104`. Any intermediate decoded sample satisfying `|v| > kSampleSafetyLimit` MUST be rejected.
- **`bit_width(x)`:** For unsigned integer `x > 0`, returns `floor(log2(x)) + 1` (number of bits required to represent `x`); `bit_width(0) = 0`.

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
  - For hybrid lossy streams (`.takx` with `Lossy` flag set), the `.takx` footer MD5 hashes the decoded lossy PCM; the paired `.takxc` sidecar stores both `lossy_md5` and `orig_md5` (the original lossless PCM MD5).

---

## 2. Main Container Layout (`TKX2`)

A `.takx` file consists of:
1. A fixed 34-byte `StreamHeader`.
2. Zero or more typed chunks (`WaveMeta`, `TagMeta`, `AudioFrame`, `SeekTable`).
3. A fixed 49-byte `StreamFooter` terminating the stream.

### 2.1 `StreamHeader` (34 Bytes)

| Offset | Size | Type | Field | Normative Rules |
| :---: | :---: | :--- | :--- | :--- |
| `0` | 4 | bytes | `Magic` | MUST equal ASCII `"TKX2"` (`54 4B 58 32`). |
| `4` | 1 | `u8` | `Version` | MUST equal `2`. |
| `5` | 1 | `u8` | `Flags` | Bitmask (see below). Bits `6..7` (`0xC0`) MUST be `0`. |
| `6` | 1 | `u8` | `SampleFormat` | `0=Int8`, `1=Int16`, `2=Int24`, `3=Int32`, `4=Float32`, `5=Float64`. Values `> 5` MUST be rejected. |
| `7` | 1 | `u8` | `BitsPerSample` | MUST match `SampleFormat`: `Int8 -> 8`, `Int16 -> 16`, `Int24 -> 24`, `Int32 -> 32`, `Float32 -> 32`, `Float64 -> 64`. |
| `8` | 4 | `u32` | `SampleRate` | MUST be in `[1, 768000]` Hz. |
| `12` | 2 | `u16` | `Channels` | MUST be in `[1, 32]`. |
| `14` | 4 | `u32` | `ChannelMask` | WAVEFORMATEXTENSIBLE speaker bitmask (`0` if unspecified). |
| `18` | 8 | `u64` | `TotalSamples` | Samples per channel (`0` allowed if written to non-seekable stdout; authoritative count is in `StreamFooter`). |
| `26` | 1 | `u8` | `LossyQuality` | When `Lossy` flag (`0x20`) is set, MUST be in `[0, 5]`; otherwise `0`. |
| `27` | 3 | bytes | `Reserved` | Zero-filled by encoder (`00 00 00`). |
| `30` | 4 | `u32` | `HeaderCRC32` | MUST equal `crc32_ieee(header[0..29])`. |

**`Flags` bit definitions (offset `5`):**

| Bit | Mask | Name | Meaning |
| :---: | :---: | :--- | :--- |
| `0` | `0x01` | `HasWaveMeta` | Stream includes a `WaveMeta` (`0x01`) chunk preserving RIFF/RF64 header and trailer bytes. |
| `1` | `0x02` | `HasSeekTable` | Stream includes a `SeekTable` (`0x02`) chunk referenced by `StreamFooter.SeekTableOffset`. |
| `2` | `0x04` | `HasMd5` | `StreamFooter.MD5` contains a valid PCM MD5 digest. |
| `3` | `0x08` | `ExactFile` | Original RIFF/RF64 file can be reconstructed byte-for-byte from `WaveMeta` + decoded PCM. |
| `4` | `0x10` | `HasTags` | Stream includes a `TagMeta` (`0x03`) chunk. |
| `5` | `0x20` | `Lossy` | Stream contains perceptually quantized audio (`.takxc` sidecar may restore lossless PCM). |
| `6..7` | `0xC0` | Reserved | MUST be `0`. |

### 2.2 Generic Chunk Framing

Every chunk except `StreamFooter` (`0xFF`) uses this 13-byte envelope:

| Offset | Size | Type | Field | Description |
| :---: | :---: | :--- | :--- | :--- |
| `0` | 1 | `u8` | `ChunkType` | `0x01=WaveMeta`, `0x02=SeekTable`, `0x03=TagMeta`, `0x10=AudioFrame`, `0x11=CorrFrame` (`.takxc` only). Any other non-`0xFF` type MUST be rejected during sequential decode. |
| `1` | 8 | `u64` | `PayloadLength` | Byte length `N` of `Payload`. Safety caps: `WaveMeta <= 256 MiB`, all other chunks `<= 64 MiB`. |
| `9` | `N` | bytes | `Payload` | Chunk-specific data. |
| `9+N` | 4 | `u32` | `ChunkCRC32` | MUST equal `crc32_chunk(ChunkType, N, Payload)`. |

### 2.3 Chunk Payloads

#### `WaveMeta` (`ChunkType = 0x01`)

| Offset | Size | Type | Field |
| :---: | :---: | :--- | :--- |
| `0` | 8 | `u64` | `head_len` (RIFF/RF64 bytes up to and including `"data"` chunk size field) |
| `8` | 8 | `u64` | `tail_len` (trailing chunks following PCM data) |
| `16` | `head_len` | bytes | `head` |
| `16+head_len` | `tail_len` | bytes | `tail` |

Validation: `PayloadLength >= 16` and `16 + head_len + tail_len == PayloadLength`.

#### `TagMeta` (`ChunkType = 0x03`)

| Field | Type | Validation |
| :--- | :--- | :--- |
| `count` | `u32` | `count <= 65536`. |
| For `i` in `0..count-1`: | | |
| `  key_len` | `u32` | `1 <= key_len <= 1,048,576` (`1 MiB`). |
| `  val_len` | `u32` | `0 <= val_len <= 16,777,216` (`16 MiB`). |
| `  key` | `u8[key_len]` | UTF-8 key bytes. |
| `  val` | `u8[val_len]` | UTF-8 value bytes. |

Validation: Total consumed bytes MUST equal `PayloadLength` (no trailing bytes).

#### `AudioFrame` (`ChunkType = 0x10`)

| Offset | Size | Type | Field | Validation |
| :---: | :---: | :--- | :--- | :--- |
| `0` | 8 | `u64` | `start_sample` | Starting per-channel sample index. Sequential decode requires `start_sample == expected_next_sample`. |
| `8` | 4 | `u32` | `n_samples` | Samples per channel in this frame. MUST be in `[1, 65536]`. |
| `12` | `N-12` | bytes | `FrameBody` | Integer frame (§3), Float32 frame (§5.1), or Float64 frame (§5.2) according to `StreamHeader.SampleFormat`. |

#### `SeekTable` (`ChunkType = 0x02`)

| Case | Layout | Validation |
| :--- | :--- | :--- |
| Empty (`count == 0`) | `count: u32 = 0` | `PayloadLength` MUST equal `4`. |
| Non-empty (`1 <= count <= 2^24`) | `count: u32`, `base_offset: u64`, then `count` entries of `(delta_offset: u32, n_samples_minus_1: u16)` | `PayloadLength` MUST equal `12 + 6 * count`. |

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
| `25` | 16 | bytes | `MD5` | Canonical PCM MD5 digest (zeroed if `HasMd5` is clear). |
| `41` | 4 | `u32` | `FooterCRC32` | MUST equal `crc32_ieee(footer[0..40])`. |
| `45` | 4 | bytes | `FooterMagic` | MUST equal ASCII `"2XKT"` (`32 58 4B 54`). |

### 2.5 Random-Access Seek Semantics

When decoding a sample range `[start_sample, end_sample)` on a seekable stream:
- The library API (`TakxCodec::decode_stream`) clamps `range_start = min(start_sample, info.total_samples)` and `range_end = min(end_sample, info.total_samples)` (or `info.total_samples` when no end is specified). If `range_end < range_start`, decoding fails. If `range_start == range_end` (including `start_sample >= total_samples`), the decoder emits 0 PCM samples (synthesized WAV header only).
- The `takc --seek` CLI validates `start < end` before invoking `decode_stream`.
- If a valid CRC-verified `SeekTable` is present, the decoder binary-searches for the first entry with `start_sample + n_samples > range_start` and seeks directly to `entry.file_offset`.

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
| `6` | 3-Step Reversible Lifting (2 ch) | `S1 = L - P1(R); M2 = R + U2(S1); S3 = S1 - P3(M2); [0]=M2, [1]=S3` | `S1 = S3 + P3(M2)` (`e[2]`); `R = M2 - U2(S1)` (`e[1]`); `L = S1 + P1(R)` (`e[0]`); `[0]=L, [1]=R` |
| `7` | Sub-Block M-S + FIR (2 ch) | M-S, then `B` sub-block edges `0 -> 1` on `S` | For `b=0..B-1`, apply `e[b]` (`add`) over `[b*blen, min(N, (b+1)*blen))` if `n_taps > 0`, then inverse M-S |

3. **`DecorrEdge` record:**
   - `parent` (`u8`), `child` (`u8`): MUST satisfy `parent < C`, `child < C`, `parent != child`.
   - `delay` (`i8`): MUST be in `[-12, +12]`.
   - `n_taps` (`u8`): MUST be in `{0, 1, 3, 5, 9, 15, 23, 31}`.
   - `taps[0..n_taps-1]` (`i16 LE` each, Q13 signed weights).
4. **Edge list (present only for `decorr_type` in `{4, 5, 6, 7}`):**
   - `n_edges` (`u8`):
     - Mode `4`: `n_edges < C`; every `child` MUST be distinct; graph MUST be acyclic.
     - Mode `5`: `n_edges` MUST equal `1`.
     - Mode `6`: `n_edges` MUST equal `3` (`e[0]=P1`, `e[1]=U2`, `e[2]=P3`).
     - Mode `7`: `n_edges = B` MUST be in `[2, 8]`; every edge MUST have `parent == 0` and `child == 1`; `blen = (N + B - 1) / B`.
   - Followed by `n_edges` `DecorrEdge` records.
5. **Post-LPC residual cross-channel FIR:**
   - `post_fir_flag` (`u8`): MUST be `0` or `1`.
   - If `1`: one `DecorrEdge` record (`post_edge`).

**Exact `DecorrEdge` arithmetic (`apply_edge_fir_range`):**
- If `n_taps == 0`: direct difference/sum over `[s0, s1)`: `child[i] += parent[i]` (decode `add`) or `child[i] -= parent[i]` (decode `sub`, used for lifting `U2`).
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
  Each updated `child[i]` MUST satisfy `|child[i]| <= kSampleSafetyLimit`.

### 3.2 Deterministic Channel Topology (`ch_order` and `parent_of`)

Channels are serialized and decoded in topological order `ch_order` so that each child channel's parent residuals are already decoded:

- `decorr_type == 0`: `ch_order = [0, 1, ..., C-1]`, `parent_of[c] = -1`.
- `decorr_type == 1, 3, 6, 7`: `ch_order = [0, 1]`, `parent_of = [-1, 0]`.
- `decorr_type == 2`: `ch_order = [1, 0]`, `parent_of = [1, -1]`.
- `decorr_type == 4, 5`: `parent_of[e.child] = e.parent` for each edge `e`. `ch_order` lists all root channels (`parent_of[c] == -1`) in ascending channel index order, followed by `e.child` for each edge `e` in stored edge order. The decoder MUST verify that `ch_order` is a valid topological sort (every `parent_of[c] >= 0` appears strictly before `c`).

### 3.3 Per-Channel Syntax (Repeated for `ch` in `ch_order`)

1. **`ch_hdr` (`u8`):**
   - Bit `0` (`0x01`): `all_zero`. If `1`, `planar[ch][0..N-1] = 0` and **no further bytes exist for this channel**.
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
     - Bits `0..1`: `grid_mode` (`0..3`, PARCOR companding grid).
     - Bit `2` (`0x04`): `has_dsh`. If `1`, read `dshift` (`u8`, MUST be in `[1, 12]`); else `dshift = 0`.
     - Bit `3` (`0x08`): `has_ltp` (Stage 2 3-tap pitch predictor present).
     - Bit `4` (`0x10`): `has_sparse` (Stage 3 sparse long-lag LPC present).
     - Bit `5` (`0x20`): `is_q15` (PARCOR expansion uses `qbits = 15` instead of `13`).
     - Bit `6` (`0x40`): `is_direct` (Direct Q15 LPC taps instead of PARCOR).
     - Bit `7` (`0x80`): reserved, MUST be `0`.
   - **Stage 1 Dense LPC parameters:**
     - **If `is_direct == 1` (`unpack_direct_lpc_q15`):**
       - `P` (`u8`, MUST be `<= 252` and `<= pos + len`).
       - If `P > 0`: 1-or-2-byte length `nbytes`: read `b0`; if `(b0 & 0x80) != 0`, `nbytes = (b0 & 0x7F) | (u16(b1) << 7)` else `nbytes = b0`. MUST satisfy `nbytes <= 1024`.
       - Within `nbytes` via `FastBitReader`, for `g = 0, 4, 8, ... < P` (`cnt = min(4, P - g)`):
         - Read 5-bit `code`. If `code == 0`, all `cnt` taps are `0`. Else `code` MUST be `<= 19`, `w = code + 1` (`2..20`), and read `cnt` signed `w`-bit two's-complement taps (`(raw ^ sign_bit) - sign_bit`), each MUST be in `[-524287, +524287]`.
       - Sets `qbits = 15`, `c_rev32[P - 1 - j] = c_lag[j]` (trimmed of trailing zeros), and `prog_rev` empty.
     - **If `is_direct == 0` (`unpack_parcor_codes` + `expand_parcor_levinson`):**
       - `P` (`u8`, MUST be `<= 252` and `<= pos + len`).
       - If `P > 0`: 1-or-2-byte `nbytes <= 1024` (same encoding as direct LPC).
       - Within `nbytes` via `FastBitReader`, for `g = 0, 4, 8, ... < P` (`cnt = min(4, P - g)`):
         - Let `small_hdr = (parcor_code_limit(g, grid_mode) <= 127)`.
         - `hdr_bits = small_hdr ? 3 : 4`; `max_code = small_hdr ? 7 : 11`.
         - Read `hdr_bits`-bit `code`. If `code == 0`, all `cnt` codes are `0`. Else `code` MUST be `<= max_code`, `w = code + 1`, read `cnt` signed `w`-bit values `q[g + j]`, each MUST satisfy `|q[g + j]| <= parcor_code_limit(g + j, grid_mode)`.
       - Expand `q` via exact 64-bit integer Levinson-Durbin (§3.4) with `qbits = is_q15 ? 15 : 13` and `need_progressive = (pos == 0)`.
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

**Exact 64-bit Q20 Levinson-Durbin expansion (`expand_parcor_levinson`):**
Trim trailing zero codes from `q` so `P` is the effective order. Let `q_shift = 20 - qbits` (`7` for Q13, `5` for Q15) and `q_round = 1 << (q_shift - 1)`. Maintain `a[0..P-1] = 0` in Q20:
```text
for m in 0 .. P-1:
    Km = i64(dequant_parcor_q15(m, q[m], grid_mode))
    for j in 0 .. (m/2)-1:
        aj = a[j]; am = a[m - 1 - j]
        a[j]         = aj + ((Km * am + 16384) >> 15)
        a[m - 1 - j] = am + ((Km * aj + 16384) >> 15)
    if (m & 1) != 0:
        mid = m / 2
        a[mid] = a[mid] + ((Km * a[mid] + 16384) >> 15)
    a[m] = Km << 5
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
       - `E = sum_{j=0..63}(u64(u32(i32(x_reg[j]) * i32(x_reg[j]))))`.
       - `denom = (E >> 8) + 256`.
       - `r_sh = clamp(r_val >> nlms_shift, -2^30, 2^30)`.
       - `g = i16(clamp((r_sh * mu) / i64(denom), -16384, 16384))`.
       - If `g != 0`: for `j = 0..63`, `dw = (i32(x_reg[j]) * i32(g) + 16384) >> 15`, `w[j] = clamp(w[j] + dw, -1900, 1900)`.
     - `hist[temp_taps + i] = clamp_reg16(e_val, nlms_shift)`.

2. **v2.1 Cascaded Block-Tiled Q15 Huber-NLMS (`ext_v21 == true`):**
   - Apply stages **in reverse order** `s = n_stages - 1` down to `0` in-place on `planar[ch]`.
   - Constants:
     - `kHuberTaps[8]    = {16, 32, 64, 128, 256, 512, 32, 64}`
     - `kHuberIsCross[8] = {false, false, false, false, false, false, true, true}`
     - `kHuberMu[8]      = {16, 28, 48, 80, 128, 192, 288, 416}`
     - `kRecipQ15[16]    = {31775, 29959, 28340, 26887, 25575, 24385, 23302, 22310, 21400, 20560, 19784, 19065, 18396, 17772, 17190, 16644}`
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
       - `E = E + u64(x_in * x_in) - u64(x_out * x_out)`.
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
     sum = 512 + sum_{k=0..k_sparse-1, i >= sp_lags[k]}(sp_taps[k] * sf_ptr[i - sp_lags[k]])
     sf_ptr[i] += (sum >> 10)   // check safety limit
     ```
   - **Stage 2 LTP Pitch** (`if has_ltp`):
     For `i = pitch_lag + 1 .. len - 1`:
     ```text
     pred = (p0 * sf_ptr[i - lag + 1] + p1 * sf_ptr[i - lag] + p2 * sf_ptr[i - lag - 1] + 512) >> 10
     sf_ptr[i] += pred          // check safety limit
     ```
   - **Stage 1 Dense LPC** (`if P > 0`):
     Let `rshift = qbits - dshift`, and `bias = (qbits == 13) ? 4096 : (1 << (qbits - dshift - 1))`.
     (Note: Legacy Q13 always uses fixed rounding bias `4096` even when `dshift > 0`; Q15 uses `1 << (qbits - dshift - 1)`.)
     - Warmup samples (only when `pos < P`, for `gi = pos .. min(pos + len, P) - 1`):
       - `gi == 0`: unchanged (`pred = 0`).
       - Else if `gi < prog_rev.size()`: `pred = (bias + sum_{j=0..gi-1}(i64(prog_rev[gi][j]) * (planar[ch][j] >> dshift))) >> rshift`.
       - Else (direct Q15 LPC when `pos == 0`): `pred = planar[ch][gi - 1]`.
       - If `RangeClamp` active: `pred = clamp(pred, lo, hi)`.
       - `planar[ch][gi] += pred` (check safety limit).
     - Main body (`gi = max(pos, P) .. pos + len - 1`):
       ```text
       sum = bias + sum_{j=0..P-1}(i64(c_rev32[j]) * (planar[ch][gi - P + j] >> dshift))
       pred = sum >> rshift
       if range_clamp.active: pred = clamp(pred, range_clamp.lo, range_clamp.hi)
       planar[ch][gi] += pred   // check safety limit
       ```
2. **Channel `pre_diff`:** If `pre_diff == 1`, for `i = 1..N-1`: `planar[ch][i] += planar[ch][i - 1]` (check safety limit).
3. **Channel `extra_wb`:** If `extra_wb > 0`, verify `|v| <= (kSampleSafetyLimit >> extra_wb)` and shift `planar[ch][i] <<= extra_wb`.

#### Step D: Invert Multichannel Decorrelation, `frame_diff`, and `common_wb`

1. Invert `decorr_type` per §3.1 table.
2. Invert `frame_diff`: repeat `frame_diff` times (`0`, `1`, or `2`), for every channel `ch = 0..C-1` and `i = 1..N-1`: `planar[ch][i] += planar[ch][i - 1]` (check safety limit).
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

### 4.1 Modes 0, 1, and 2

- **Mode 0 (`AllZero`):** Sets `out[0..len-1] = 0`. Consumes 1 byte.
- **Mode 1 (`Constant`):** Reads `v = i64(read_u64_le(data + 1))` and fills `out[0..len-1] = v`. Consumes 9 bytes.
- **Mode 2 (`GolombRice`):**
  - Byte `1`: `k` (`u8`, MUST be `<= 31`).
  - Remaining bytes via `FastBitReader`: for each `i = 0..len-1`, read unary quotient `q` as the count of `0`-bits terminated by a single `1`-bit (MUST reject if `q > 4096`), then read `k` remainder bits `rem`, reconstruct `u = (q << k) | rem`, and `out[i] = zigzag_decode(u)`.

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
   - `flags` (`u8`): `shape = flags & 3`, `seg_idx = (flags >> 2) & 3`, `mod_mode = (flags >> 4) & 3` (MUST be `<= 2`), bits `6..7` MUST be `0`.
   - If `mod_mode == 2`: require `parent_res != nullptr`; read `par_gain` (`u8`, MUST be `!= 0`).
   - `meta_bytes` (`u16 LE`), followed by `meta_bytes` bytes of segment scale trajectory.
2. **Segment scale trajectory (`seg_len = 1 << (5 + seg_idx)` in `{32, 64, 128, 256}`):**
   - `num_segs = (len + seg_len - 1) >> (5 + seg_idx)`.
   - Via `FastBitReader`: `cur_m = read_bits(7)` (MUST be `<= 115`), `seg_m[0] = cur_m`.
   - For `b = 1..num_segs-1`:
     - `1`: stay (`delta = 0`).
     - `01` + `neg (1 bit)`: `delta = neg ? -1 : +1`.
     - `001` + `neg (1 bit)`: `delta = neg ? -2 : +2`.
     - `0001` + `sub (2 bits)`: `mag = 3 + (sub & 1)`, `delta = (sub & 2) ? -mag : +mag`.
     - `0000` + `m (7 bits)`: absolute reset `cur_m = m`.
     - After each step, `cur_m` MUST be in `[0, 115]`.
3. **rANS header and streams:**
   - `rans_bytes` (`u24 LE`), `state[0..3]` (`4 × u32 LE`, each `>= 2^23`), `rans_payload[rans_bytes]`, `extra_payload` (remaining bytes, `FastBitReader`).
4. **Precomputed frequency tables (`kParamGgdFreqs[4][16][45]` in `include/takx/takx_rans.hpp`):**
   - **Normative frozen-table quirk:** 63 of the 64 rows sum to `4096`. Row `(shape = 3, scale = 15)` in the frozen v2 table sums to `4076`, leaving `dec_slots[4076..4095]` zero-filled. Independent decoders MUST reproduce the exact `kParamGgdFreqs` table verbatim (without renormalizing row `(3, 15)` to 4096) for bit-exact v2 Mode 4 interoperability.
5. **Mode-to-`(kb, lut_idx)` and modulation:**
   - If `mode < 16`: `kb = 0, lut_idx = mode`; else `kb = (mode - 12) >> 2, lut_idx = 12 + ((mode - 12) & 3)`.
   - `mod_mode == 0`: `m = seg_m[idx >> seg_shift]`.
   - `mod_mode == 1`: per-lane `prev_q[l]` initialized to `8`; if `prev_q >= 22`, `m = min(115, base_m + 1)`; else if `prev_q <= 2 && base_m >= 4`, `m = max(0, base_m - 1)`. After decoding quotient `q`, update `prev_q[l] = (prev_q[l] + min(q, 1024) + 1) >> 1`.
   - `mod_mode == 2`: `u_p(j) = min(zigzag_encode(parent_res[clamp(j, 0, len-1)]), 2^36)`, `env_q4 = (u_p(idx-1) + 2*u_p(idx) + u_p(idx+1)) << 2`, `scaled_pe = (env_q4 * par_gain + 32) >> 6`. Compare against `ref_q4 = param_mode_mu_q4(base_m)` using `kBaseMuQ4[16] = {3, 6, 9, 13, 18, 26, 34, 46, 59, 76, 96, 112, 128, 152, 181, 215}` shifted left by `min(kb, 30)`:
     - `scaled_pe > 2 * ref_q4` -> `+2`; else `> ref_q4 + (ref_q4 >> 1)` -> `+1`; else `2 * scaled_pe < ref_q4 && base_m >= 4` -> `-1` (clamped to `[0, 115]`).
6. **Lane layout (contiguous quarters) & 45-symbol decode:**
   - Same quarter-block lane ordering as Mode 3 (`out[l * base_len + k]`, tail in lane 3).
   - `rans_get`: 12-bit lookup `st & 4095`, `st = freq * (st >> 12) + bias`, 8-bit renorm while `st < 2^23`.
   - Quotient `q`: `sym < 32 -> sym`; `32 <= sym < 44 -> tidx = sym - 32, nb = 4 + (tidx >> 1), q = ((2 | (tidx & 1)) << nb) | read_bits(nb)`; `sym == 44 -> bw = read_bits(6) + 1, q = read_bits(bw)`.
   - `lo = (kb > 0) ? read_bits(kb) : 0`; `out[idx] = zigzag_decode((q << kb) | lo)`.

### 4.4 Mode 5 (`FastRans16`, Default v2.1 4-Way 16-Bit-Renorm Mag+Sign rANS)

Constants: `kFastProbBits = 11`, `kFastProbScale = 2048`, `kRans16L = 2^16 = 65536`, `kFastSyms = 25`.

1. **Header:**
   - `flags` (`u8`): `shape = flags & 7` (`0..7`), `seg_idx = (flags >> 3) & 3`, `mod_mode = (flags >> 5) & 3` (MUST be `<= 2`), bit `7` MUST be `0`.
   - If `mod_mode == 2`: require `parent_res != nullptr`; read `par_gain` (`u8`, MUST be `!= 0`).
   - `meta_bytes` (`u16 LE`), followed by `meta_bytes` bytes of segment scale trajectory.
2. **Segment scale trajectory (`seg_shift = 4 + seg_idx`, `seg_len` in `{16, 32, 64, 128}`):**
   - `num_segs = (len + seg_len - 1) >> seg_shift`.
   - Via `FastBitReader`: `cur_m = read_bits(8)`, `seg_m[0] = cur_m`.
   - For `b = 1..num_segs-1`:
     - `1`: stay (`delta = 0`).
     - `01` + `neg (1 bit)`: `delta = neg ? -1 : +1`.
     - `001` + `neg (1 bit)`: `delta = neg ? -2 : +2`.
     - `0001` + `neg (1 bit)` + `sub (2 bits)`: `mag = 3 + sub` (`3..6`), `delta = neg ? -mag : +mag`.
     - `0000` + `m (8 bits)`: absolute reset `cur_m = m`.
     - After each step, `cur_m` MUST be in `[0, 255]`.
3. **rANS header and streams:**
   - `rans_words` (`u24 LE`): number of **16-bit LE words** (`rans_bytes = rans_words * 2`).
   - `state[0..3]` (`4 × u32 LE`, each MUST be `>= 65536`).
   - `rans_payload`: `rans_words` little-endian `u16` words (`rans_bytes` bytes).
   - `extra_payload`: remaining bytes (`FastBitReader`).
4. **Precomputed frequency tables (`kFastGgdFreqs[8][24][25]` in `include/takx/takx_rans_tables.hpp`):**
   - Every one of the `8 × 24 = 192` rows sums strictly to `2048` with every symbol frequency `>= 1`.
5. **Mode-to-`(kb, lut_idx)` and modulation:**
   - If `mode < 16`: `kb = 0, lut_idx = mode`; else `kb = 1 + ((mode - 16) >> 3), lut_idx = 16 + ((mode - 16) & 7)`.
   - `mod_mode == 0`: `m = seg_m[i >> seg_shift]`.
   - `mod_mode == 1`: per-lane `lane_ema[0..3]` initialized to `4`. Thresholds on `lane_ema[i & 3]`:
     - `>= 12`: `min(255, base_m + 3)`
     - `>= 8`: `min(255, base_m + 2)`
     - `>= 6`: `min(255, base_m + 1)`
     - `<= 1 && base_m >= 8`: `max(0, base_m - 2)`
     - `<= 2 && base_m >= 6`: `max(0, base_m - 1)`
     - Update after decoding `q`: `lane_ema[l] = (lane_ema[l] + min(q, 512) + 1) >> 1`.
   - `mod_mode == 2`: `abs_p(j) = min(|parent_res[clamp(j, 0, len-1)]|, 2^36)`, `env_q4 = (abs_p(i-1) + 2*abs_p(i) + abs_p(i+1)) << 2`, `sp = (env_q4 * par_gain + 32) >> 6`. Reference `ref_q4 = fast_mode_mu_q4(base_m)` using `kBaseMuQ4[24] = {1, 1, 2, 4, 5, 8, 11, 15, 19, 24, 30, 36, 44, 52, 62, 73, 40, 44, 48, 52, 57, 62, 67, 73}` shifted left by `min(kb, 30)` when `base_m >= 16`:
     - `sp > 2 * ref_q4`: `+4`; else `> ref_q4 + (ref_q4 >> 1)`: `+2`; else `> ref_q4 + (ref_q4 >> 2)`: `+1`;
     - else `4 * sp < ref_q4 && base_m >= 8`: `-3`; else `2 * sp < ref_q4 && base_m >= 6`: `-2`; else `3 * sp < 2 * ref_q4 && base_m >= 4`: `-1` (clamped to `[0, 255]`).
6. **Lane layout (sample-interleaved `lane = i & 3`) & Mag+Sign decode:**
   - **Critical difference from Modes 3–4:** Sample `i` (`0..len-1`) is decoded from `state[i & 3]`!
   - Single-step 16-bit-renorm rANS decode:
     ```text
     slot = dec_slots[lut_idx][st & 2047]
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

### 5.1 `Float32` Frame (`decode_float32_frame`)

- Byte `0`: `mode`:
  - `0x00`: All samples across all channels are `+0.0` (`0x00000000`). Payload length is 1 byte.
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
      d_sh = (u32(i32(hi_buf[i])) << ki) | lo
      out_bits[ch][i] = (rbits + (d_sh << mant_tz)) mod 2^32
      ```

### 5.2 `Float64` Frame (`decode_float64_frame`)

Identical structure to `Float32`, with the following exact constants:
- `mode`: `0x00` (all `+0.0`, `0x0000000000000000`) or `0x01` (any other mode MUST be rejected).
- `exp_shift` (`i8`): MUST be in `[-80, +80]`.
- `implied_ref_exp = 1023 + (27 - exp_shift)`.
- `mant_tz`: MUST be `<= 53` (`53` = zero mantissa error).
- Per-sample reconstruction when `mant_tz < 53`:
  ```text
  q = q_planar[ch][i]
  rbits = bit_cast<u64>(double(q) * inv_scale)
  ki = (q == 0) ? 0 : clamp(25 + (implied_ref_exp - int((rbits >> 52) & 0x7FF)) - int(mant_tz), 0, 52)
  lo = (ki > 0) ? tbr.read_bits(ki) : 0
  d_sh = (u64(hi_buf[i]) << ki) | lo
  out_bits[ch][i] = (rbits + (d_sh << mant_tz)) mod 2^64
  ```

---

## 6. Hybrid Lossless Correction Sidecar (`TKXC`)

When a stream is encoded with `-lossy<0..5> -c`, a paired `.takxc` file stores modular per-frame deltas that restore the exact original lossless PCM (and original RIFF/RF64 file when `ExactFile` is set).

### 6.1 `CorrHeader` (62 Bytes)

| Offset | Size | Type | Field | Validation |
| :---: | :---: | :--- | :--- | :--- |
| `0` | 4 | bytes | `Magic` | MUST equal `"TKXC"`. |
| `4` | 1 | `u8` | `Version` | MUST equal `2`. |
| `5` | 1 | `u8` | `OrigFormat` | MUST match `.takx` `SampleFormat` (`0..5`). |
| `6` | 1 | `u8` | `OrigBps` | MUST match `format_bits_per_sample(OrigFormat)`. |
| `7` | 1 | `u8` | `Flags` | Uses same bitmasks (`HasWaveMeta`, `HasSeekTable`, `ExactFile`). |
| `8` | 4 | `u32` | `SampleRate` | MUST match `.takx` `SampleRate`. |
| `12` | 2 | `u16` | `Channels` | MUST match `.takx` `Channels`. |
| `14` | 8 | `u64` | `TotalSamples` | Samples per channel. |
| `22` | 16 | bytes | `LossyMD5` | Expected MD5 of the paired `.takx` lossy PCM. |
| `38` | 16 | bytes | `OrigMD5` | Expected MD5 of the restored lossless PCM. |
| `54` | 4 | `u32` | `Reserved` | Zero (`0`). |
| `58` | 4 | `u32` | `HeaderCRC32` | MUST equal `crc32_ieee(corr_hdr[0..57])`. |

### 6.2 `CorrFrame` (`ChunkType = 0x11`)

Chunk payload begins with `start_sample` (`u64 LE`) and `n_samples` (`u32 LE`), which MUST match the corresponding `.takx` `AudioFrame`. The remaining bytes (`corr_body`) encode the modular difference `orig - lossy`:

- **Integer formats (`Int8..Int32`):** `corr_body` is a complete `decode_int_frame` payload (`diff[ch][i]`). Restore via `planar[ch][i] += diff[ch][i]`.
- **`Float32`:** For each channel `ch = 0..C-1`, `rlen` (`u32 LE`) + `rlen` bytes decoded by `decode_residuals` into `diff[0..N-1]`. Restore via `bits[ch][i] = (bits[ch][i] + u32(i32(diff[i]))) mod 2^32`.
- **`Float64`:** For each channel `ch = 0..C-1`, `rlen` (`u32 LE`) + `rlen` bytes decoded by `decode_residuals` into `diff[0..N-1]`. Restore via `bits[ch][i] = (bits[ch][i] + u64(diff[i])) mod 2^64`.

### 6.3 `CorrFooter` (65 Bytes, `ChunkType = 0xFF`)

| Offset | Size | Type | Field | Validation |
| :---: | :---: | :--- | :--- | :--- |
| `0` | 1 | `u8` | `Type` | MUST equal `0xFF`. |
| `1` | 8 | `u64` | `TotalSamples` | MUST match decoded sample count. |
| `9` | 8 | `u64` | `TotalFrames` | MUST match decoded frame count. |
| `17` | 8 | `u64` | `SeekTableOffset` | Byte offset of `.takxc` `SeekTable` chunk (`0` if absent). |
| `25` | 16 | bytes | `LossyMD5` | MUST match computed MD5 of `.takx` lossy PCM. |
| `41` | 16 | bytes | `OrigMD5` | MUST match computed MD5 of restored lossless PCM. |
| `57` | 4 | `u32` | `FooterCRC32` | MUST equal `crc32_ieee(corr_footer[0..56])`. |
| `61` | 4 | bytes | `FooterMagic` | MUST equal ASCII `"CXKT"`. |

---

## 7. Normative Decoder Pseudocode

```text
function decode_takx(stream, corr_stream = null):
    hdr = parse_and_verify_header(read_exact(stream, 34))
    if corr_stream != null:
        chdr = parse_and_verify_corr_header(read_exact(corr_stream, 62))
        require(chdr.format == hdr.format and chdr.channels == hdr.channels and chdr.sr == hdr.sr)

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
        require(crc32_chunk(ctype, plen, payload) == crc)

        if ctype == 0x01: parse_wave_meta(payload)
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
                md5_main.update(final_pcm)
            emit_pcm(final_pcm)
        else:
            reject("unknown chunk type")

    require(saw_footer)
    require(expected_sample == footer.total_samples and decoded_frames == footer.total_frames)
    if hdr.has_md5:
        require(md5_main.finalize() == footer.md5)
    if corr_stream != null:
        cfooter = read_until_corr_footer(corr_stream)
        require(cfooter.total_samples == expected_sample and cfooter.total_frames == decoded_frames)
        if hdr.has_md5:
            require(md5_main.digest() == cfooter.lossy_md5)
            require(md5_restored.finalize() == cfooter.orig_md5)
```

---

## 8. Mandatory Rejection Rules (Conformance Checklist)

A conforming decoder MUST reject (never silently produce corrupted PCM or read out of bounds on) all of the following:

1. **Header errors:** Truncated header (`< 34` bytes), magic `!= "TKX2"`, `version != 2`, header CRC-32 mismatch, non-zero reserved flags (`flags & 0xC0`), `SampleFormat > 5`, mismatched `BitsPerSample`, `Channels` outside `1..32`, `SampleRate` outside `1..768000`, `LossyQuality > 5` when `Lossy` flag is set.
2. **Container & integrity errors:** Chunk CRC-32 mismatch, chunk exceeding safety cap (`256 MiB` metadata / `64 MiB` frame), unknown chunk type during sequential decode, non-contiguous `AudioFrame.start_sample`, `n_samples == 0` or `> 65536`, missing/truncated footer, footer magic `!= "2XKT"`, footer CRC-32 mismatch, total sample or frame count mismatch vs footer, PCM MD5 mismatch (when `HasMd5` is set and verification is enabled).
3. **Frame & predictor errors:** Reserved bit set in `hdr0` (`0x80`) or `sf_flags` (`0x80`) or extended `nlms_hdr` (`0x70`), `frame_diff > 2`, `decorr_type > 7`, stereo decorrelation on `Channels != 2`, invalid `DecorrEdge` (`parent/child >= C`, `parent == child`, `|delay| > 12`, invalid `n_taps`, cyclic/duplicate-child/non-topological forest), `post_fir_flag > 1`, `nlms_shift > 24`, Huber `n_stages > 4` or `shift_s` outside `[-8, +24]`, `RangeClamp` `ctype > 2` or `lo > hi`, `n_sf` outside `2..16` or invalid subframe lengths, `dshift` outside `1..12`, `P > 252` or `P > pos + len`, PARCOR/direct LPC `nbytes > 1024` or out-of-range group width/tap, invalid LTP lag or sparse count/lag, cross-channel NLMS/Huber-NLMS/rANS referencing a missing or all-zero parent channel, or any intermediate sample exceeding `|v| > 2^42` or final integer sample exceeding its format range.
4. **Entropy errors:** Unknown `ResidualMode > 5`, Rice `k > 31` or quotient `> 4096`, `Rans1Ctx` frequency sum `!= 2048` or `max_s >= 64`, initial rANS state `< kRansL` (`2^23` for Modes 3–4, `2^16` for Mode 5), Mode 4/5 reserved flags set, `mod_mode > 2`, zero `par_gain`, out-of-range segment scale (`> 115` in Mode 4, `< 0` or `> 255` in Mode 5), rANS payload underrun, or extra-bitstream truncation.
5. **Hybrid `.takxc` errors:** Bad magic (`!= "TKXC"` / `"CXKT"`), CRC-32 mismatch, audio parameter mismatch vs `.takx`, frame alignment mismatch (`start_sample` or `n_samples`), missing footer, `lossy_md5` mismatch (wrong sidecar paired), or `orig_md5` mismatch.
