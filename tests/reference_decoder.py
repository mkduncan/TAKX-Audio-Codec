#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Independent TAK-X (TKX2 / TKXC) reference decoder written directly from docs/TAKX_FORMAT.md.

Shares no code with src/. Loads normative rANS frequency tables from
docs/takx_rans_tables.json (verified by SHA-256) and implements every container,
integer frame, IEEE-754 float frame, hybrid correction sidecar, random-access
seek, and mandatory rejection rule (R8.1-R8.96) specified in docs/TAKX_FORMAT.md.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import pathlib
import struct
import sys
import zlib
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Sequence, Tuple

# ---------------------------------------------------------------------------
# Constants (docs/TAKX_FORMAT.md §§1-6)
# ---------------------------------------------------------------------------
K_TABLES_SHA256 = "3d63d07019470646fd617daf16174aceff499a23698d7b79bb1b2e030c783e03"

K_SAFETY_LIMIT = 1 << 42
K_LEVINSON_LIMIT = 1 << 48
K_MAX_META_CHUNK = 256 * 1024 * 1024
K_MAX_FRAME_CHUNK = 64 * 1024 * 1024
K_MAX_SEEK_ENTRIES = 11_184_808
K_MAX_FRAME_SAMPLES = 65536
K_MAX_LPC_ORDER = 252
K_MAX_LPC_NBYTES = 1024

K_HEADER_SIZE = 34
K_FOOTER_SIZE = 49
K_CORR_HEADER_SIZE = 62
K_CORR_FOOTER_SIZE = 65

FLAG_HAS_WAVE_META = 0x01
FLAG_HAS_SEEK_TABLE = 0x02
FLAG_HAS_MD5 = 0x04
FLAG_EXACT_FILE = 0x08
FLAG_HAS_TAGS = 0x10
FLAG_LOSSY = 0x20

CHUNK_WAVE_META = 0x01
CHUNK_SEEK_TABLE = 0x02
CHUNK_TAGS = 0x03
CHUNK_AUDIO_FRAME = 0x10
CHUNK_CORR_FRAME = 0x11
CHUNK_FOOTER = 0xFF

FMT_INT8 = 0
FMT_INT16 = 1
FMT_INT24 = 2
FMT_INT32 = 3
FMT_FLOAT32 = 4
FMT_FLOAT64 = 5

FMT_BPS = {
    FMT_INT8: 8,
    FMT_INT16: 16,
    FMT_INT24: 24,
    FMT_INT32: 32,
    FMT_FLOAT32: 32,
    FMT_FLOAT64: 64,
}

INT_FMT_BOUNDS = {
    FMT_INT8: (-128, 127),
    FMT_INT16: (-32768, 32767),
    FMT_INT24: (-8388608, 8388607),
    FMT_INT32: (-(1 << 31), (1 << 31) - 1),
}

VALID_DECORR_TAPS = {0, 1, 3, 5, 9, 15, 23, 31}

K_HUBER_TAPS = (16, 32, 64, 128, 256, 512, 32, 64)
K_HUBER_IS_CROSS = (False, False, False, False, False, False, True, True)
K_HUBER_MU = (16, 28, 48, 80, 128, 192, 288, 416)
K_RECIP_Q15 = (
    31775, 29959, 28340, 26887, 25575, 24385, 23302, 22310,
    21400, 20560, 19784, 19065, 18396, 17772, 17190, 16644,
)

K_PARAM_BASE_MU_Q4 = (3, 6, 9, 13, 18, 26, 34, 46, 59, 76, 96, 112, 128, 152, 181, 215)
K_FAST_BASE_MU_Q4 = (
    1, 1, 2, 4, 5, 8, 11, 15, 19, 24, 30, 36, 44, 52, 62, 73,
    40, 44, 48, 52, 57, 62, 67, 73,
)

U32_MASK = 0xFFFFFFFF
U64_MASK = 0xFFFFFFFFFFFFFFFF


class TakxFormatError(ValueError):
    """Raised whenever a stream violates a mandatory rule in docs/TAKX_FORMAT.md §8."""

    def __init__(self, rule: str, message: str):
        super().__init__(f"[{rule}] {message}")
        self.rule = rule
        self.detail = message


# ---------------------------------------------------------------------------
# §1 Primitive Operations
# ---------------------------------------------------------------------------
def clamp(v: int, lo: int, hi: int) -> int:
    if v < lo:
        return lo
    if v > hi:
        return hi
    return v


def trunc_div(a: int, b: int) -> int:
    """Exact signed integer division truncating toward zero (§1.1)."""
    q = abs(a) // abs(b)
    return -q if (a < 0) ^ (b < 0) else q


def as_u32(v: int) -> int:
    return v & U32_MASK


def as_i32(v: int) -> int:
    v &= U32_MASK
    return v - 0x100000000 if (v & 0x80000000) else v


def as_u64(v: int) -> int:
    return v & U64_MASK


def as_i64(v: int) -> int:
    v &= U64_MASK
    return v - 0x10000000000000000 if (v & 0x8000000000000000) else v


def check_safety(v: int, what: str = "sample") -> int:
    if v > K_SAFETY_LIMIT or v < -K_SAFETY_LIMIT:
        raise TakxFormatError("R8.65", f"TAK-X {what} overflow exceeds 2^42")
    return v


def zigzag_encode(r: int) -> int:
    r64 = as_i64(r)
    sign_mask = U64_MASK if r64 < 0 else 0
    return ((as_u64(r64) << 1) ^ sign_mask) & U64_MASK


def zigzag_decode(u: int) -> int:
    u64 = u & U64_MASK
    return as_i64((u64 >> 1) ^ ((0 - (u64 & 1)) & U64_MASK))


def crc32_ieee(data: bytes) -> int:
    return zlib.crc32(data) & U32_MASK


def crc32_chunk(ctype: int, plen: int, payload: bytes) -> int:
    c = zlib.crc32(struct.pack("<BQ", ctype & 0xFF, plen))
    return zlib.crc32(payload, c) & U32_MASK


class ByteReader:
    """Bounds-checked little-endian byte reader using subtraction checks."""

    def __init__(self, data: bytes, offset: int = 0):
        self.data = memoryview(data)
        self.pos = offset
        self.end = len(data)

    def remaining(self) -> int:
        return self.end - self.pos

    def has(self, n: int) -> bool:
        return n >= 0 and n <= (self.end - self.pos)

    def read_bytes(self, n: int, rule: str, msg: str) -> bytes:
        if not self.has(n):
            raise TakxFormatError(rule, msg)
        out = bytes(self.data[self.pos : self.pos + n])
        self.pos += n
        return out

    def read_u8(self, rule: str, msg: str) -> int:
        if not self.has(1):
            raise TakxFormatError(rule, msg)
        v = self.data[self.pos]
        self.pos += 1
        return v

    def read_i8(self, rule: str, msg: str) -> int:
        v = self.read_u8(rule, msg)
        return v - 256 if v >= 128 else v

    def read_u16(self, rule: str, msg: str) -> int:
        return struct.unpack("<H", self.read_bytes(2, rule, msg))[0]

    def read_i16(self, rule: str, msg: str) -> int:
        return struct.unpack("<h", self.read_bytes(2, rule, msg))[0]

    def read_u24(self, rule: str, msg: str) -> int:
        b = self.read_bytes(3, rule, msg)
        return b[0] | (b[1] << 8) | (b[2] << 16)

    def read_u32(self, rule: str, msg: str) -> int:
        return struct.unpack("<I", self.read_bytes(4, rule, msg))[0]

    def read_i32(self, rule: str, msg: str) -> int:
        return struct.unpack("<i", self.read_bytes(4, rule, msg))[0]

    def read_u64(self, rule: str, msg: str) -> int:
        return struct.unpack("<Q", self.read_bytes(8, rule, msg))[0]


class FastBitReader:
    """LSB-first bounded bitstream reader (§1.2)."""

    def __init__(self, data: bytes, rule: str = "R8.76", err_msg: str = "truncated bitstream"):
        self.data = data
        self.byte_pos = 0
        self.buf = 0
        self.avail = 0
        self.rule = rule
        self.err_msg = err_msg

    def _refill(self, need: int) -> None:
        while self.avail < need and self.byte_pos < len(self.data):
            self.buf |= self.data[self.byte_pos] << self.avail
            self.byte_pos += 1
            self.avail += 8
        if self.avail < need:
            raise TakxFormatError(self.rule, self.err_msg)

    def read_bits(self, n: int) -> int:
        if n == 0:
            return 0
        if n > 32:
            lo = self.read_bits(32)
            hi = self.read_bits(n - 32)
            return lo | (hi << 32)
        if self.avail < n:
            self._refill(n)
        val = self.buf & ((1 << n) - 1)
        self.buf >>= n
        self.avail -= n
        return val

    def read_signed_bits(self, w: int) -> int:
        raw = self.read_bits(w)
        sign_bit = 1 << (w - 1)
        return (raw ^ sign_bit) - sign_bit

    def read_unary_zeros(self, max_zeros: int = 4096) -> int:
        q = 0
        while q <= max_zeros:
            bit = self.read_bits(1)
            if bit == 1:
                return q
            q += 1
        raise TakxFormatError("R8.69", "Golomb-Rice unary quotient exceeds 4096")


# ---------------------------------------------------------------------------
# Normative rANS Frequency Tables (docs/takx_rans_tables.json)
# ---------------------------------------------------------------------------
_RANS_TABLES_CACHE: Optional[Tuple[list, list]] = None


def _default_tables_path() -> pathlib.Path:
    return pathlib.Path(__file__).resolve().parent.parent / "docs" / "takx_rans_tables.json"


def load_rans_slot_tables(path: Optional[pathlib.Path] = None) -> Tuple[list, list]:
    """Load and build normative Mode 4 and Mode 5 rANS slot tables from JSON."""
    global _RANS_TABLES_CACHE
    if path is None and _RANS_TABLES_CACHE is not None:
        return _RANS_TABLES_CACHE

    tpath = path or _default_tables_path()
    raw = tpath.read_bytes()
    actual_sha = hashlib.sha256(raw).hexdigest()
    if actual_sha != K_TABLES_SHA256:
        raise RuntimeError(
            f"docs/takx_rans_tables.json SHA-256 mismatch: expected {K_TABLES_SHA256}, got {actual_sha}"
        )
    doc = json.loads(raw.decode("utf-8"))

    # Mode 4: [4][16][4096] -> (sym, freq, bias)
    param_vals = doc["kParamGgdFreqs"]["values"]
    param_slots = []
    for sh in range(4):
        sh_list = []
        for sc in range(16):
            row = param_vals[sh][sc]
            slots = [(0, 1, 0)] * 4096  # Normative §4.3: row (3,15) slots 4076..4095 -> (0, 1, 0)
            cum = 0
            for sym, freq in enumerate(row):
                for j in range(freq):
                    slots[cum + j] = (sym, freq, j)
                cum += freq
            sh_list.append(slots)
        param_slots.append(sh_list)

    # Mode 5: [8][24][2048] -> (sym, freq, bias)
    fast_vals = doc["kFastGgdFreqs"]["values"]
    fast_slots = []
    for sh in range(8):
        sh_list = []
        for sc in range(24):
            row = fast_vals[sh][sc]
            slots = [None] * 2048
            cum = 0
            for sym, freq in enumerate(row):
                for j in range(freq):
                    slots[cum + j] = (sym, freq, j)
                cum += freq
            assert cum == 2048
            sh_list.append(slots)
        fast_slots.append(sh_list)

    if path is None:
        _RANS_TABLES_CACHE = (param_slots, fast_slots)
    return param_slots, fast_slots


# ---------------------------------------------------------------------------
# §4 Residual Entropy Coding (Modes 0..5)
# ---------------------------------------------------------------------------
def _token_extra_bits_mode3(sym: int) -> int:
    if sym < 32:
        return 0
    if sym < 60:
        return 4 + ((sym - 32) >> 1)
    return (24, 32, 40, 64)[sym - 60]


def _decode_token_mode3(sym: int, ex: int) -> int:
    if sym < 32:
        return sym
    if sym < 60:
        idx = sym - 32
        nb = 4 + (idx >> 1)
        return ((2 | (idx & 1)) << nb) | ex
    return ex


def _param_scale_to_kb_lut(scale: int) -> Tuple[int, int]:
    if scale < 16:
        return 0, scale
    return (scale - 12) >> 2, 12 + ((scale - 12) & 3)


def _fast_scale_to_kb_lut(scale: int) -> Tuple[int, int]:
    if scale < 16:
        return 0, scale
    return 1 + ((scale - 16) >> 3), 16 + ((scale - 16) & 7)


def decode_residuals(data: bytes, length: int, parent_res: Optional[Sequence[int]] = None) -> List[int]:
    """Decode a residual payload per §4 (Modes 0..5)."""
    r = ByteReader(data)
    if r.remaining() == 0:
        raise TakxFormatError("R8.67", "empty residual payload")
    mode = r.read_u8("R8.67", "empty residual payload")
    if mode > 5:
        raise TakxFormatError("R8.67", f"unknown residual mode {mode}")

    if mode == 0:
        return [0] * length

    if mode == 1:
        v = as_i64(r.read_u64("R8.68", "truncated Constant residual payload"))
        return [v] * length

    if mode == 2:
        k = r.read_u8("R8.69", "truncated Golomb-Rice header")
        if k > 31:
            raise TakxFormatError("R8.69", f"invalid Golomb-Rice parameter k={k}")
        br = FastBitReader(data[r.pos :], "R8.69", "truncated Golomb-Rice bitstream")
        out = [0] * length
        for i in range(length):
            q = br.read_unary_zeros(4096)
            rem = br.read_bits(k)
            out[i] = zigzag_decode(((q << k) | rem) & U64_MASK)
        return out

    if mode == 3:
        # Empirical 64-symbol 4-way 8-bit-renorm rANS (§4.2)
        hdr = r.read_u8("R8.70", "truncated Rans1Ctx frequency table")
        freqs = [0] * 64
        if hdr & 0x80:
            sym = hdr & 0x7F
            if sym >= 64:
                raise TakxFormatError("R8.70", f"invalid single-symbol index {sym}")
            freqs[sym] = 2048
        else:
            max_s = hdr
            if max_s >= 64:
                raise TakxFormatError("R8.70", f"invalid max_s {max_s}")
            mask_bytes = (max_s + 8) // 8
            mask = r.read_bytes(mask_bytes, "R8.70", "truncated Rans1Ctx symbol bitmask")
            fsum = 0
            for s in range(max_s + 1):
                if (mask[s >> 3] & (1 << (s & 7))) != 0:
                    b0 = r.read_u8("R8.70", "truncated Rans1Ctx frequency varint")
                    if b0 < 128:
                        v = b0
                    else:
                        b1 = r.read_u8("R8.70", "truncated Rans1Ctx frequency varint")
                        v = (b0 & 0x7F) | (b1 << 7)
                    freqs[s] = v + 1
                    fsum += v + 1
            if fsum != 2048:
                raise TakxFormatError("R8.70", f"Rans1Ctx frequency sum {fsum} != 2048")

        slots = [None] * 2048
        cum = 0
        for sym, freq in enumerate(freqs):
            for j in range(freq):
                slots[cum + j] = (sym, freq, j)
            cum += freq

        if not r.has(19):
            raise TakxFormatError("R8.76", "truncated Rans1Ctx stream header")
        rans_bytes = r.read_u24("R8.76", "truncated Rans1Ctx header")
        state = [r.read_u32("R8.76", "truncated Rans1Ctx states") for _ in range(4)]
        for st in state:
            if st < (1 << 23):
                raise TakxFormatError("R8.71", "Rans1Ctx initial state < 2^23")
        rans_payload = r.read_bytes(rans_bytes, "R8.76", "truncated Rans1Ctx payload")
        extra_br = FastBitReader(data[r.pos :], "R8.76", "truncated Rans1Ctx extra bitstream")
        rpos = 0
        rlen = len(rans_payload)

        def rans_get(lane: int) -> int:
            nonlocal rpos
            st = state[lane]
            sym, freq, bias = slots[st & 2047]
            st = freq * (st >> 11) + bias
            while st < (1 << 23):
                if rpos >= rlen:
                    raise TakxFormatError("R8.76", "Rans1Ctx payload underrun")
                st = (st << 8) | rans_payload[rpos]
                rpos += 1
            state[lane] = st
            return sym

        out = [0] * length
        base_len = length // 4
        rem = length - 4 * base_len
        for k in range(base_len):
            for lane in range(4):
                sym = rans_get(lane)
                nb = _token_extra_bits_mode3(sym)
                ex = extra_br.read_bits(nb) if nb > 0 else 0
                out[lane * base_len + k] = zigzag_decode(_decode_token_mode3(sym, ex))
        for rr in range(rem):
            sym = rans_get(3)
            nb = _token_extra_bits_mode3(sym)
            ex = extra_br.read_bits(nb) if nb > 0 else 0
            out[4 * base_len + rr] = zigzag_decode(_decode_token_mode3(sym, ex))
        return out

    param_slots, fast_slots = load_rans_slot_tables()

    if mode == 4:
        # Legacy v2 ParametricGgdRans (§4.3)
        flags = r.read_u8("R8.76", "truncated ParametricGgdRans flags")
        if flags & 0xC0:
            raise TakxFormatError("R8.72", "ParametricGgdRans reserved flag bits set")
        shape = flags & 3
        seg_idx = (flags >> 2) & 3
        mod_mode = (flags >> 4) & 3
        if mod_mode > 2:
            raise TakxFormatError("R8.72", f"invalid ParametricGgdRans mod_mode {mod_mode}")
        par_gain = 64
        if mod_mode == 2:
            if parent_res is None:
                raise TakxFormatError("R8.74", "cross-channel ParametricGgdRans missing parent channel")
            par_gain = r.read_u8("R8.76", "truncated ParametricGgdRans par_gain")
            if par_gain == 0:
                raise TakxFormatError("R8.74", "ParametricGgdRans par_gain == 0")
        meta_bytes = r.read_u16("R8.76", "truncated ParametricGgdRans meta_bytes")
        if not r.has(meta_bytes + 19):
            raise TakxFormatError("R8.76", "truncated ParametricGgdRans stream header")

        seg_shift = 5 + seg_idx
        seg_len = 1 << seg_shift
        num_segs = (length + seg_len - 1) >> seg_shift
        meta_payload = r.read_bytes(meta_bytes, "R8.76", "truncated ParametricGgdRans meta")
        mbr = FastBitReader(meta_payload, "R8.76", "truncated ParametricGgdRans trajectory")
        cur_scale = mbr.read_bits(7)
        if cur_scale > 115:
            raise TakxFormatError("R8.75", f"invalid ParametricGgdRans initial scale {cur_scale}")
        seg_scale = [0] * num_segs
        seg_scale[0] = cur_scale
        for b in range(1, num_segs):
            if mbr.read_bits(1) == 1:
                pass
            elif mbr.read_bits(1) == 1:
                cur_scale += -1 if mbr.read_bits(1) else 1
            elif mbr.read_bits(1) == 1:
                cur_scale += -2 if mbr.read_bits(1) else 2
            elif mbr.read_bits(1) == 1:
                sub = mbr.read_bits(2)
                mag = 3 + (sub & 1)
                cur_scale += -mag if (sub & 2) else mag
            else:
                cur_scale = mbr.read_bits(7)
            if cur_scale < 0 or cur_scale > 115:
                raise TakxFormatError("R8.75", f"ParametricGgdRans scale out of range: {cur_scale}")
            seg_scale[b] = cur_scale

        rans_bytes = r.read_u24("R8.76", "truncated ParametricGgdRans rans_bytes")
        state = [r.read_u32("R8.76", "truncated ParametricGgdRans states") for _ in range(4)]
        for st in state:
            if st < (1 << 23):
                raise TakxFormatError("R8.71", "ParametricGgdRans initial state < 2^23")
        rans_payload = r.read_bytes(rans_bytes, "R8.76", "truncated ParametricGgdRans payload")
        extra_br = FastBitReader(data[r.pos :], "R8.76", "truncated ParametricGgdRans extra bitstream")
        rpos = 0
        rlen = len(rans_payload)
        sh_slots = param_slots[shape]

        def rans_get_p(lane: int, lut_idx: int) -> int:
            nonlocal rpos
            st = state[lane]
            sym, freq, bias = sh_slots[lut_idx][st & 4095]
            st = freq * (st >> 12) + bias
            while st < (1 << 23):
                if rpos >= rlen:
                    raise TakxFormatError("R8.76", "ParametricGgdRans underrun")
                st = (st << 8) | rans_payload[rpos]
                rpos += 1
            state[lane] = st
            return sym

        out = [0] * length
        base_len = length // 4
        rem = length - 4 * base_len
        prev_q = [8, 8, 8, 8]

        def decode_one_p(lane: int, idx: int) -> None:
            base_s = seg_scale[idx >> seg_shift]
            if mod_mode == 0:
                sc = base_s
            elif mod_mode == 1:
                pq = prev_q[lane]
                if pq >= 22:
                    sc = min(115, base_s + 1)
                elif pq <= 2 and base_s >= 4:
                    sc = max(0, base_s - 1)
                else:
                    sc = base_s
            else:
                u0 = min(zigzag_encode(parent_res[idx - 1 if idx > 0 else 0]), 1 << 36)
                u1 = min(zigzag_encode(parent_res[idx]), 1 << 36)
                u2 = min(zigzag_encode(parent_res[idx + 1 if idx + 1 < length else length - 1]), 1 << 36)
                env_q4 = (u0 + 2 * u1 + u2) << 2
                scaled_pe = (env_q4 * par_gain + 32) >> 6
                bkb, blut = _param_scale_to_kb_lut(base_s)
                ref_q4 = K_PARAM_BASE_MU_Q4[blut] << min(bkb, 30)
                if scaled_pe > 2 * ref_q4:
                    delta = 2
                elif scaled_pe > ref_q4 + (ref_q4 >> 1):
                    delta = 1
                elif 2 * scaled_pe < ref_q4 and base_s >= 4:
                    delta = -1
                else:
                    delta = 0
                sc = clamp(base_s + delta, 0, 115)

            kb, lut_idx = _param_scale_to_kb_lut(sc)
            sym = rans_get_p(lane, lut_idx)
            if sym < 32:
                q = sym
            elif sym < 44:
                tidx = sym - 32
                nb = 4 + (tidx >> 1)
                q = ((2 | (tidx & 1)) << nb) | extra_br.read_bits(nb)
            else:
                bw = extra_br.read_bits(6) + 1
                q = extra_br.read_bits(bw)
            lo = extra_br.read_bits(kb) if kb > 0 else 0
            out[idx] = zigzag_decode(((q << kb) | lo) & U64_MASK)
            if mod_mode != 0:
                prev_q[lane] = (prev_q[lane] + min(q, 1024) + 1) >> 1

        for k in range(base_len):
            for lane in range(4):
                decode_one_p(lane, lane * base_len + k)
        for rr in range(rem):
            decode_one_p(3, 4 * base_len + rr)
        return out

    # Mode 5: FastRans16 (§4.4)
    flags = r.read_u8("R8.76", "truncated FastRans16 flags")
    if flags & 0x80:
        raise TakxFormatError("R8.73", "FastRans16 reserved flag bit set")
    shape = flags & 7
    seg_idx = (flags >> 3) & 3
    mod_mode = (flags >> 5) & 3
    if mod_mode > 2:
        raise TakxFormatError("R8.73", f"invalid FastRans16 mod_mode {mod_mode}")
    par_gain = 64
    if mod_mode == 2:
        if parent_res is None:
            raise TakxFormatError("R8.74", "cross-channel FastRans16 missing parent channel")
        par_gain = r.read_u8("R8.76", "truncated FastRans16 par_gain")
        if par_gain == 0:
            raise TakxFormatError("R8.74", "FastRans16 par_gain == 0")
    meta_bytes = r.read_u16("R8.76", "truncated FastRans16 meta_bytes")
    if not r.has(meta_bytes + 19):
        raise TakxFormatError("R8.76", "truncated FastRans16 stream header")

    seg_shift = 4 + seg_idx
    seg_len = 1 << seg_shift
    num_segs = (length + seg_len - 1) >> seg_shift
    meta_payload = r.read_bytes(meta_bytes, "R8.76", "truncated FastRans16 meta")
    mbr = FastBitReader(meta_payload, "R8.76", "truncated FastRans16 trajectory")
    cur_scale = mbr.read_bits(8)
    seg_scale = [0] * num_segs
    seg_scale[0] = cur_scale
    for b in range(1, num_segs):
        if mbr.read_bits(1) == 1:
            pass
        elif mbr.read_bits(1) == 1:
            cur_scale += -1 if mbr.read_bits(1) else 1
        elif mbr.read_bits(1) == 1:
            cur_scale += -2 if mbr.read_bits(1) else 2
        elif mbr.read_bits(1) == 1:
            neg = mbr.read_bits(1)
            mag = 3 + mbr.read_bits(2)
            cur_scale += -mag if neg else mag
        else:
            cur_scale = mbr.read_bits(8)
        if cur_scale < 0 or cur_scale > 255:
            raise TakxFormatError("R8.75", f"FastRans16 scale out of range: {cur_scale}")
        seg_scale[b] = cur_scale

    rans_words = r.read_u24("R8.76", "truncated FastRans16 rans_words")
    rans_bytes = rans_words * 2
    state = [r.read_u32("R8.76", "truncated FastRans16 states") for _ in range(4)]
    for st in state:
        if st < 65536:
            raise TakxFormatError("R8.71", "FastRans16 initial state < 65536")
    rans_payload = r.read_bytes(rans_bytes, "R8.76", "truncated FastRans16 payload")
    extra_br = FastBitReader(data[r.pos :], "R8.76", "truncated FastRans16 extra bitstream")
    rpos = 0
    rlen = len(rans_payload)
    sh_slots = fast_slots[shape]

    out = [0] * length
    lane_ema = [4, 4, 4, 4]
    for i in range(length):
        lane = i & 3
        base_s = seg_scale[i >> seg_shift]
        if mod_mode == 0:
            sc = base_s
        elif mod_mode == 1:
            ema = lane_ema[lane]
            if ema >= 12:
                sc = min(255, base_s + 3)
            elif ema >= 8:
                sc = min(255, base_s + 2)
            elif ema >= 6:
                sc = min(255, base_s + 1)
            elif ema <= 1 and base_s >= 8:
                sc = max(0, base_s - 2)
            elif ema <= 2 and base_s >= 6:
                sc = max(0, base_s - 1)
            else:
                sc = base_s
        else:
            a0 = min(abs(parent_res[i - 1 if i > 0 else 0]), 1 << 36)
            a1 = min(abs(parent_res[i]), 1 << 36)
            a2 = min(abs(parent_res[i + 1 if i + 1 < length else length - 1]), 1 << 36)
            env_q4 = (a0 + 2 * a1 + a2) << 2
            sp = (env_q4 * par_gain + 32) >> 6
            bkb, blut = _fast_scale_to_kb_lut(base_s)
            ref_q4 = K_FAST_BASE_MU_Q4[base_s] if base_s < 16 else (K_FAST_BASE_MU_Q4[blut] << min(bkb, 30))
            if sp > 2 * ref_q4:
                delta = 4
            elif sp > ref_q4 + (ref_q4 >> 1):
                delta = 2
            elif sp > ref_q4 + (ref_q4 >> 2):
                delta = 1
            elif 4 * sp < ref_q4 and base_s >= 8:
                delta = -3
            elif 2 * sp < ref_q4 and base_s >= 6:
                delta = -2
            elif 3 * sp < 2 * ref_q4 and base_s >= 4:
                delta = -1
            else:
                delta = 0
            sc = clamp(base_s + delta, 0, 255)

        kb, lut_idx = _fast_scale_to_kb_lut(sc)
        st = state[lane]
        sym, freq, bias = sh_slots[lut_idx][st & 2047]
        st = freq * (st >> 11) + bias
        if st < 65536:
            if rlen - rpos < 2:
                raise TakxFormatError("R8.76", "FastRans16 payload underrun")
            word = rans_payload[rpos] | (rans_payload[rpos + 1] << 8)
            rpos += 2
            st = (st << 16) | word
        state[lane] = st

        if sym < 16:
            q = sym
        elif sym < 24:
            tidx = sym - 16
            nb = 3 + (tidx >> 1)
            q = ((2 | (tidx & 1)) << nb) | extra_br.read_bits(nb)
        else:
            bw = extra_br.read_bits(6) + 1
            q = extra_br.read_bits(bw)
        lo = extra_br.read_bits(kb) if kb > 0 else 0
        mag = ((q << kb) | lo) & U64_MASK
        neg = extra_br.read_bits(1) if mag != 0 else 0
        out[i] = as_i64(((mag ^ ((0 - neg) & U64_MASK)) + neg) & U64_MASK)
        if mod_mode == 1:
            lane_ema[lane] = (lane_ema[lane] + min(q, 512) + 1) >> 1
    return out


# ---------------------------------------------------------------------------
# §3 Predictor Arithmetic Primitives (Exported for Known-Answer Tests)
# ---------------------------------------------------------------------------
def parcor_code_limit(m: int, grid_mode: int) -> int:
    if grid_mode == 0:
        return 511 if m < 2 else (127 if m < 4 else 63)
    if grid_mode == 1:
        return 1023 if m < 2 else (255 if m < 8 else 127)
    if grid_mode == 2:
        return 2047 if m < 32 else 1365
    return 511 if m < 2 else (63 if m < 4 else 31)


def dequant_parcor_q15(m: int, q: int, grid_mode: int) -> int:
    a = abs(q)
    if grid_mode == 3:
        if m < 2:
            ac = min(a, 511)
            if ac <= 256:
                mag = ac * 96
            elif ac <= 384:
                mag = 24576 + (ac - 256) * 48
            else:
                mag = 30720 + (ac - 384) * 16
        elif m < 4:
            mag = min(a, 63) * 512
        else:
            mag = min(a, 31) * 1024
    elif grid_mode == 0:
        if m < 2:
            ac = min(a, 511)
            if ac <= 256:
                mag = ac * 96
            elif ac <= 384:
                mag = 24576 + (ac - 256) * 48
            else:
                mag = 30720 + (ac - 384) * 16
        elif m < 4:
            mag = min(a, 127) * 256
        else:
            mag = min(a, 63) * 512
    elif grid_mode == 1:
        if m < 2:
            ac = min(a, 1023)
            if ac <= 512:
                mag = ac * 48
            elif ac <= 768:
                mag = 24576 + (ac - 512) * 24
            else:
                mag = 30720 + (ac - 768) * 8
        elif m < 8:
            mag = min(a, 255) * 128
        else:
            mag = min(a, 127) * 256
    else:
        if m < 2:
            ac = min(a, 2047)
            if ac <= 1024:
                mag = ac * 24
            elif ac <= 1536:
                mag = 24576 + (ac - 1024) * 12
            else:
                mag = 30720 + (ac - 1536) * 4
        elif m < 8:
            ac = min(a, 2047)
            if ac <= 1536:
                mag = ac * 18
            else:
                mag = 27648 + (ac - 1536) * 10
        elif m < 32:
            mag = min(a, 2047) * 16
        else:
            mag = min(a, 1365) * 24
    mag = min(mag, 32764)
    return -mag if q < 0 else mag


def expand_parcor_levinson(
    q_codes: Sequence[int], grid_mode: int, need_progressive: bool, qbits: int = 13
) -> Tuple[List[int], List[List[int]]]:
    """Exact Levinson-Durbin expansion (§3.4). Returns (c_rev32, prog_rev)."""
    p = len(q_codes)
    while p > 0 and q_codes[p - 1] == 0:
        p -= 1
    if p == 0:
        return [], []
    q_shift = 20 - qbits
    q_round = 1 << (q_shift - 1)
    a = [0] * p
    prog_rev: List[List[int]] = [[] for _ in range(p)] if (need_progressive and p > 1) else []

    for m in range(p):
        km = dequant_parcor_q15(m, q_codes[m], grid_mode)
        for j in range(m // 2):
            aj = a[j]
            am = a[m - 1 - j]
            nj = aj + ((km * am + 16384) >> 15)
            nm = am + ((km * aj + 16384) >> 15)
            if abs(nj) > K_LEVINSON_LIMIT or abs(nm) > K_LEVINSON_LIMIT:
                raise TakxFormatError("R8.60", "Levinson-Durbin expansion overflow > 2^48")
            a[j] = nj
            a[m - 1 - j] = nm
        if m & 1:
            mid = m // 2
            nmid = a[mid] + ((km * a[mid] + 16384) >> 15)
            if abs(nmid) > K_LEVINSON_LIMIT:
                raise TakxFormatError("R8.60", "Levinson-Durbin expansion overflow > 2^48")
            a[mid] = nmid
        a[m] = km << 5
        order = m + 1
        if need_progressive and order < p:
            row = [0] * order
            for j in range(order):
                row[order - 1 - j] = clamp(-((a[j] + q_round) >> q_shift), -16777215, 16777215)
            prog_rev[order] = row

    c_rev32 = [0] * p
    for j in range(p):
        c_rev32[p - 1 - j] = clamp(-((a[j] + q_round) >> q_shift), -16777215, 16777215)
    return c_rev32, prog_rev


@dataclass
class DecorrEdge:
    parent: int
    child: int
    delay: int
    n_taps: int
    taps: List[int]


def apply_edge_fir_range(
    parent: Sequence[int],
    child: List[int],
    n_samples: int,
    s0: int,
    s1: int,
    edge: DecorrEdge,
    is_add: bool = True,
) -> None:
    """Apply DecorrEdge inverse FIR over [s0, s1) (§3.1)."""
    if edge.n_taps == 0:
        for i in range(s0, s1):
            v = child[i] + parent[i] if is_add else child[i] - parent[i]
            child[i] = check_safety(v, "decorr edge")
        return
    half_w = edge.n_taps // 2
    d = edge.delay
    taps = edge.taps
    for i in range(s0, s1):
        s = 4096
        base = i - d - half_w
        for t in range(edge.n_taps):
            idx = base + t
            if 0 <= idx < n_samples:
                s += taps[t] * parent[idx]
        pred = s >> 13
        v = child[i] + pred if is_add else child[i] - pred
        child[i] = check_safety(v, "decorr edge FIR")


def run_nlms_legacy(
    in_buf: Sequence[int],
    nlms_mode: int,
    nlms_shift: int,
    parent_lpc: Optional[Sequence[int]] = None,
) -> List[int]:
    """Invert legacy v2 64-tap NLMS (§3.5 Step A.1)."""
    n = len(in_buf)
    if nlms_mode == 0:
        return list(in_buf)
    if nlms_mode == 3 and parent_lpc is None:
        raise TakxFormatError("R8.64", "cross-channel legacy NLMS missing parent channel")
    mu = {1: 640, 2: 1664, 3: 1152}[nlms_mode]
    temp_taps = 48 if nlms_mode == 3 else 64

    def clamp_reg16(v: int) -> int:
        return clamp(v >> nlms_shift, -16383, 16383)

    w = [0] * 64
    hist = [0] * (temp_taps + n)
    par16 = [clamp_reg16(parent_lpc[i]) for i in range(n)] if nlms_mode == 3 else []
    out = [0] * n

    for i in range(n):
        x_reg = hist[i : i + temp_taps]
        if nlms_mode == 3:
            for k in range(16):
                x_reg.append(par16[clamp(i - 8 + k, 0, n - 1)])
        sum32 = 2048
        for j in range(64):
            sum32 += w[j] * x_reg[j]
        pred = as_i64(((as_u64(as_i32(sum32) >> 12)) << nlms_shift) & U64_MASK)
        r_val = in_buf[i]
        e_val = check_safety(r_val + pred, "legacy NLMS")
        out[i] = e_val
        if r_val != 0:
            # Normative exact 64-bit unsigned energy sum (§3.5 Step A.1)
            energy = 0
            for j in range(64):
                energy += x_reg[j] * x_reg[j]
            denom = (energy >> 8) + 256
            r_sh = clamp(r_val >> nlms_shift, -(1 << 30), 1 << 30)
            g = clamp(trunc_div(r_sh * mu, denom), -16384, 16384)
            if g != 0:
                for j in range(64):
                    dw = (x_reg[j] * g + 16384) >> 15
                    w[j] = clamp(w[j] + dw, -1900, 1900)
        hist[temp_taps + i] = clamp_reg16(e_val)
    return out


@dataclass
class HuberStage:
    tap_code: int
    mu_code: int
    batch_code: int
    leak: bool
    shift_s: int
    huber_code: int
    init_reg_code: int


def run_huber_nlms(
    ch: List[int], stage: HuberStage, parent_lpc: Optional[Sequence[int]] = None
) -> List[int]:
    """Invert one v2.1 Cascaded Block-Tiled Q15 Huber-NLMS stage in-place (§3.5 Step A.2)."""
    n = len(ch)
    t_len = K_HUBER_TAPS[stage.tap_code]
    is_cross = K_HUBER_IS_CROSS[stage.tap_code]
    mu_q10 = K_HUBER_MU[stage.mu_code]
    if is_cross and parent_lpc is None:
        raise TakxFormatError("R8.64", "cross-channel Huber-NLMS missing parent channel")

    if stage.tap_code == 0 and stage.batch_code == 0:
        b_size = 1
    elif stage.batch_code == 0:
        b_size = 4
    else:
        b_size = 8

    reg_eps = 16 << stage.init_reg_code
    huber_q2 = 0 if stage.huber_code == 0 else (6 + 2 * (stage.huber_code - 1))
    s = stage.shift_s

    def scale_reg16_bi(v: int) -> int:
        sv = (v >> s) if s >= 0 else (clamp(v, -(1 << 30), 1 << 30) << (-s))
        return clamp(sv, -16383, 16383)

    def scale_pred_q15_bi(dot: int) -> int:
        if s >= 15:
            return clamp(dot, -(1 << 38), 1 << 38) << (s - 15)
        return (dot + (1 << (14 - s))) >> (15 - s)

    def scale_err_bi(r: int) -> int:
        if s >= 0:
            return clamp(r >> s, -65535, 65535)
        return clamp(clamp(r, -65535, 65535) << (-s), -65535, 65535)

    w = [0] * t_len
    reg = [0] * (n + t_len + 16)
    err_ema = 256
    energy = 0
    if is_cross:
        half_t = t_len // 2
        for idx in range(n):
            reg[half_t + idx] = scale_reg16_bi(parent_lpc[idx])
        for j in range(t_len):
            energy += reg[j] * reg[j]

    out = list(ch)
    for i in range(0, n, b_size):
        cnt = min(b_size, n - i)
        e_blk = (energy >> 6) + reg_eps
        bw = e_blk.bit_length()
        inv_mul = mu_q10 * K_RECIP_Q15[(e_blk >> (bw - 5)) & 15]
        thresh = max(4, (err_ema * huber_q2) >> 6) if huber_q2 > 0 else 65535

        abs_sum = 0
        g_blk = [0] * cnt
        any_nz = False
        for k in range(cnt):
            dot = 0
            base = i + k
            for j in range(t_len):
                dot += w[j] * reg[base + j]
            pred = scale_pred_q15_bi(dot)
            r_val = out[base]
            e_val = check_safety(r_val + pred, "Huber-NLMS")
            out[base] = e_val
            r_s = scale_err_bi(r_val)
            abs_sum += abs(r_s)
            r_clip = clamp(r_s, -thresh, thresh) if huber_q2 > 0 else r_s
            g_val = 0 if r_clip == 0 else clamp((r_clip * inv_mul) >> bw, -4096, 4096)
            g_blk[k] = g_val
            if g_val != 0:
                any_nz = True
            x_out = reg[base]
            if not is_cross:
                x_in = scale_reg16_bi(e_val)
                reg[base + t_len] = x_in
            else:
                x_in = reg[base + t_len]
            energy = energy + x_in * x_in - x_out * x_out

        if huber_q2 > 0 and cnt == b_size:
            if b_size == 8:
                err_ema = (err_ema * 3 + (abs_sum << 1) + 2) >> 2
            elif b_size == 4:
                err_ema = (err_ema * 7 + (abs_sum << 2) + 4) >> 3
            else:
                err_ema = (err_ema * 31 + (abs_sum << 4) + 16) >> 5

        if stage.leak or any_nz:
            for j in range(t_len):
                wj = w[j]
                if stage.leak:
                    wj -= wj >> 10
                dw_sum = 0
                for k in range(cnt):
                    gk = g_blk[k]
                    if gk != 0:
                        dw_sum += (reg[i + k + j] * gk + 16384) >> 15
                w[j] = clamp(wj + dw_sum, -16384, 16384)
    return out


# ---------------------------------------------------------------------------
# §3 Integer Frame Decoder
# ---------------------------------------------------------------------------
@dataclass
class SubframeParams:
    qbits: int = 13
    dshift: int = 0
    c_rev32: List[int] = field(default_factory=list)
    prog_rev: List[List[int]] = field(default_factory=list)
    has_ltp: bool = False
    pitch_lag: int = 0
    pitch_taps: Tuple[int, int, int] = (0, 0, 0)
    has_sparse: bool = False
    sp_lags: List[int] = field(default_factory=list)
    sp_taps: List[int] = field(default_factory=list)


def _read_edge(r: ByteReader, channels: int) -> DecorrEdge:
    if not r.has(4):
        raise TakxFormatError("R8.38", "truncated decorrelation edge")
    parent = r.read_u8("R8.38", "truncated decorr edge")
    child = r.read_u8("R8.38", "truncated decorr edge")
    delay = r.read_i8("R8.38", "truncated decorr edge")
    n_taps = r.read_u8("R8.38", "truncated decorr edge")
    if parent >= channels or child >= channels or parent == child:
        raise TakxFormatError("R8.39", f"invalid decorrelation edge topology ({parent}->{child})")
    if delay < -12 or delay > 12:
        raise TakxFormatError("R8.40", f"invalid decorrelation delay {delay}")
    if n_taps not in VALID_DECORR_TAPS:
        raise TakxFormatError("R8.41", f"invalid decorrelation tap count {n_taps}")
    if not r.has(n_taps * 2):
        raise TakxFormatError("R8.38", "truncated decorrelation taps")
    taps = [r.read_i16("R8.38", "truncated decorr taps") for _ in range(n_taps)]
    return DecorrEdge(parent=parent, child=child, delay=delay, n_taps=n_taps, taps=taps)


def _parse_subframe_params(r: ByteReader, pos: int, length: int) -> SubframeParams:
    sf_flags = r.read_u8("R8.54", "truncated subframe header")
    if sf_flags & 0x80:
        raise TakxFormatError("R8.54", "invalid subframe reserved flags")
    grid_mode = sf_flags & 3
    has_dsh = bool(sf_flags & 0x04)
    has_ltp = bool(sf_flags & 0x08)
    has_sparse = bool(sf_flags & 0x10)
    is_q15 = bool(sf_flags & 0x20)
    is_direct = bool(sf_flags & 0x40)

    sp = SubframeParams(has_ltp=has_ltp, has_sparse=has_sparse)
    if has_dsh:
        dsh = r.read_u8("R8.55", "truncated subframe dshift")
        if dsh == 0 or dsh > 12:
            raise TakxFormatError("R8.55", f"invalid subframe dshift {dsh}")
        sp.dshift = dsh

    if is_direct:
        p = r.read_u8("R8.57", "truncated direct LPC order")
        if p > K_MAX_LPC_ORDER or p > pos + length:
            raise TakxFormatError("R8.56", f"invalid direct LPC order {p}")
        c_lag: List[int] = []
        if p > 0:
            b0 = r.read_u8("R8.57", "truncated direct LPC nbytes")
            if b0 & 0x80:
                b1 = r.read_u8("R8.57", "truncated direct LPC nbytes")
                nbytes = (b0 & 0x7F) | (b1 << 7)
            else:
                nbytes = b0
            if nbytes > K_MAX_LPC_NBYTES:
                raise TakxFormatError("R8.57", f"direct LPC nbytes {nbytes} > 1024")
            buf = r.read_bytes(nbytes, "R8.57", "truncated direct LPC payload")
            br = FastBitReader(buf, "R8.57", "truncated direct LPC bitstream")
            c_lag = [0] * p
            for g in range(0, p, 4):
                cnt = min(4, p - g)
                code = br.read_bits(5)
                if code == 0:
                    continue
                if code > 19:
                    raise TakxFormatError("R8.58", f"invalid direct LPC width code {code}")
                w = code + 1
                for j in range(cnt):
                    val = br.read_signed_bits(w)
                    if val < -524287 or val > 524287:
                        raise TakxFormatError("R8.58", f"direct LPC tap {val} out of range")
                    c_lag[g + j] = val
        eff_p = len(c_lag)
        while eff_p > 0 and c_lag[eff_p - 1] == 0:
            eff_p -= 1
        sp.qbits = 15
        sp.c_rev32 = [c_lag[eff_p - 1 - j] for j in range(eff_p)]
        sp.prog_rev = []
    else:
        p = r.read_u8("R8.57", "truncated PARCOR order")
        if p > K_MAX_LPC_ORDER or p > pos + length:
            raise TakxFormatError("R8.56", f"invalid PARCOR LPC order {p}")
        q_codes: List[int] = []
        if p > 0:
            b0 = r.read_u8("R8.57", "truncated PARCOR nbytes")
            if b0 & 0x80:
                b1 = r.read_u8("R8.57", "truncated PARCOR nbytes")
                nbytes = (b0 & 0x7F) | (b1 << 7)
            else:
                nbytes = b0
            if nbytes > K_MAX_LPC_NBYTES:
                raise TakxFormatError("R8.57", f"PARCOR nbytes {nbytes} > 1024")
            buf = r.read_bytes(nbytes, "R8.57", "truncated PARCOR payload")
            br = FastBitReader(buf, "R8.57", "truncated PARCOR bitstream")
            q_codes = [0] * p
            for g in range(0, p, 4):
                cnt = min(4, p - g)
                small_hdr = parcor_code_limit(g, grid_mode) <= 127
                hdr_bits = 3 if small_hdr else 4
                max_code = 7 if small_hdr else 11
                code = br.read_bits(hdr_bits)
                if code == 0:
                    continue
                if code > max_code:
                    raise TakxFormatError("R8.59", f"invalid PARCOR group width code {code}")
                w = code + 1
                for j in range(cnt):
                    val = br.read_signed_bits(w)
                    lim = parcor_code_limit(g + j, grid_mode)
                    if abs(val) > lim:
                        raise TakxFormatError("R8.59", f"PARCOR code {val} exceeds limit {lim}")
                    q_codes[g + j] = val
        sp.qbits = 15 if is_q15 else 13
        sp.c_rev32, sp.prog_rev = expand_parcor_levinson(q_codes, grid_mode, pos == 0, sp.qbits)

    if has_ltp:
        if not r.has(8):
            raise TakxFormatError("R8.61", "truncated LTP header")
        lag = r.read_u16("R8.61", "truncated LTP lag")
        if lag < 32 or lag > 2048 or lag + 1 >= length:
            raise TakxFormatError("R8.61", f"invalid LTP pitch lag {lag}")
        t0 = r.read_i16("R8.61", "truncated LTP taps")
        t1 = r.read_i16("R8.61", "truncated LTP taps")
        t2 = r.read_i16("R8.61", "truncated LTP taps")
        sp.pitch_lag = lag
        sp.pitch_taps = (t0, t1, t2)

    if has_sparse:
        k_sp = r.read_u8("R8.62", "truncated sparse count")
        if k_sp == 0 or k_sp > 8:
            raise TakxFormatError("R8.62", f"invalid sparse tap count {k_sp}")
        if not r.has(k_sp * 4):
            raise TakxFormatError("R8.62", "truncated sparse taps")
        for _ in range(k_sp):
            sl = r.read_u16("R8.62", "truncated sparse lag")
            st = r.read_i16("R8.62", "truncated sparse tap")
            if sl == 0 or sl > 512:
                raise TakxFormatError("R8.62", f"invalid sparse lag {sl}")
            sp.sp_lags.append(sl)
            sp.sp_taps.append(st)
    return sp


def decode_int_frame(payload: bytes, channels: int, n_samples: int) -> List[List[int]]:
    """Decode one TAK-X integer frame (§3)."""
    r = ByteReader(payload)
    if not r.has(3):
        raise TakxFormatError("R8.33", "truncated integer frame header")
    hdr0 = r.read_u8("R8.33", "truncated frame header")
    if hdr0 & 0x80:
        raise TakxFormatError("R8.34", "invalid frame header reserved bit")
    common_wb = hdr0 & 0x1F
    frame_diff = (hdr0 >> 5) & 3
    if frame_diff > 2:
        raise TakxFormatError("R8.35", f"invalid frame_diff {frame_diff}")
    decorr_type = r.read_u8("R8.33", "truncated decorr_type")
    if decorr_type > 7:
        raise TakxFormatError("R8.36", f"unknown decorrelation type {decorr_type}")
    if channels != 2 and decorr_type in (1, 2, 3, 5, 6, 7):
        raise TakxFormatError("R8.37", "stereo decorrelation on non-stereo stream")

    forest_edges: List[DecorrEdge] = []
    if decorr_type in (4, 5, 6, 7):
        n_edges = r.read_u8("R8.38", "truncated edge count")
        if decorr_type == 6:
            if n_edges != 3:
                raise TakxFormatError("R8.42", "mode 6 requires 3 lifting edges")
            forest_edges = [_read_edge(r, channels) for _ in range(3)]
        elif decorr_type == 7:
            if n_edges < 2 or n_edges > 8:
                raise TakxFormatError("R8.42", f"mode 7 invalid sub-block count {n_edges}")
            for _ in range(n_edges):
                e = _read_edge(r, channels)
                if e.parent != 0 or e.child != 1:
                    raise TakxFormatError("R8.43", "mode 7 invalid sub-block edge direction")
                forest_edges.append(e)
        else:
            if n_edges >= channels or (decorr_type == 5 and n_edges != 1):
                raise TakxFormatError("R8.42", f"invalid forest edge count {n_edges}")
            parent_check = [-1] * channels
            for _ in range(n_edges):
                e = _read_edge(r, channels)
                if parent_check[e.child] != -1:
                    raise TakxFormatError("R8.44", "duplicate forest edge child")
                cur = e.parent
                while cur >= 0:
                    if cur == e.child:
                        raise TakxFormatError("R8.44", "cycle in forest edges")
                    cur = parent_check[cur]
                parent_check[e.child] = e.parent
                forest_edges.append(e)

    post_fir_flag = r.read_u8("R8.45", "truncated post-FIR flag")
    if post_fir_flag > 1:
        raise TakxFormatError("R8.45", f"invalid post-FIR flag {post_fir_flag}")
    post_edge = _read_edge(r, channels) if post_fir_flag == 1 else None

    # Channel topological ordering (§3.2)
    parent_of = [-1] * channels
    if decorr_type == 0:
        ch_order = list(range(channels))
    elif decorr_type in (1, 3, 6, 7):
        ch_order = [0, 1]
        parent_of = [-1, 0]
    elif decorr_type == 2:
        ch_order = [1, 0]
        parent_of = [1, -1]
    else:
        for e in forest_edges:
            parent_of[e.child] = e.parent
        ch_order = [c for c in range(channels) if parent_of[c] == -1] + [e.child for e in forest_edges]

    seen = [False] * channels
    if len(ch_order) != channels:
        raise TakxFormatError("R8.44", "invalid channel topological order")
    for ch in ch_order:
        if ch < 0 or ch >= channels or seen[ch]:
            raise TakxFormatError("R8.44", "invalid channel topological order")
        p = parent_of[ch]
        if p >= 0 and not seen[p]:
            raise TakxFormatError("R8.44", "non-topological forest edge ordering")
        seen[ch] = True

    @dataclass
    class ChMeta:
        all_zero: bool = False
        extra_wb: int = 0
        pre_diff: bool = False
        ext_v21: bool = False
        nlms_mode: int = 0
        nlms_shift: int = 0
        huber_stages: List[HuberStage] = field(default_factory=list)
        clamp_active: bool = False
        clamp_lo: int = 0
        clamp_hi: int = 0
        sf_lens: List[int] = field(default_factory=list)
        sf_params: List[SubframeParams] = field(default_factory=list)

    ch_meta = [ChMeta() for _ in range(channels)]
    planar: List[List[int]] = [[0] * n_samples for _ in range(channels)]

    # Decode channel headers & residuals in ch_order (§3.3)
    for ch in ch_order:
        cm = ch_meta[ch]
        ch_hdr = r.read_u8("R8.46", "truncated channel header")
        if ch_hdr & 0x01:
            cm.all_zero = True
            continue
        cm.extra_wb = (ch_hdr >> 1) & 0x1F
        cm.pre_diff = bool(ch_hdr & 0x40)
        multi = bool(ch_hdr & 0x80)

        nlms_hdr = r.read_u8("R8.46", "truncated NLMS header")
        if (nlms_hdr & 0x80) == 0:
            cm.ext_v21 = False
            cm.nlms_mode = nlms_hdr & 3
            cm.nlms_shift = (nlms_hdr >> 2) & 0x1F
            if cm.nlms_shift > 24:
                raise TakxFormatError("R8.47", f"invalid legacy nlms_shift {cm.nlms_shift}")
        else:
            cm.ext_v21 = True
            if nlms_hdr & 0x70:
                raise TakxFormatError("R8.48", "invalid extended NLMS reserved bits")
            n_stages = nlms_hdr & 7
            if n_stages > 4:
                raise TakxFormatError("R8.49", f"invalid Huber-NLMS stage count {n_stages}")
            has_clamp = bool(nlms_hdr & 0x08)
            if not r.has(n_stages * 3):
                raise TakxFormatError("R8.49", "truncated Huber-NLMS stage headers")
            for _ in range(n_stages):
                b0 = r.read_u8("R8.49", "truncated Huber stage")
                shift_s = r.read_i8("R8.49", "truncated Huber stage")
                b2 = r.read_u8("R8.49", "truncated Huber stage")
                if shift_s < -8 or shift_s > 24:
                    raise TakxFormatError("R8.50", f"invalid Huber shift_s {shift_s}")
                cm.huber_stages.append(
                    HuberStage(
                        tap_code=b0 & 7,
                        mu_code=(b0 >> 3) & 7,
                        batch_code=(b0 >> 6) & 1,
                        leak=bool(b0 & 0x80),
                        shift_s=shift_s,
                        huber_code=b2 & 0x0F,
                        init_reg_code=(b2 >> 4) & 0x0F,
                    )
                )
            if has_clamp:
                ctype = r.read_u8("R8.51", "truncated RangeClamp type")
                cm.clamp_active = True
                if ctype == 0:
                    cm.clamp_lo, cm.clamp_hi = -32768, 32767
                elif ctype == 1:
                    cm.clamp_lo = r.read_i16("R8.51", "truncated RangeClamp i16")
                    cm.clamp_hi = r.read_i16("R8.51", "truncated RangeClamp i16")
                elif ctype == 2:
                    cm.clamp_lo = r.read_i32("R8.51", "truncated RangeClamp i32")
                    cm.clamp_hi = r.read_i32("R8.51", "truncated RangeClamp i32")
                else:
                    raise TakxFormatError("R8.51", f"invalid RangeClamp type {ctype}")
                if cm.clamp_lo > cm.clamp_hi:
                    raise TakxFormatError("R8.51", "invalid RangeClamp bounds (lo > hi)")

        if not multi:
            cm.sf_lens = [n_samples]
        else:
            n_sf = r.read_u8("R8.52", "truncated subframe count")
            if n_sf < 2 or n_sf > 16:
                raise TakxFormatError("R8.52", f"invalid subframe count {n_sf}")
            if not r.has((n_sf - 1) * 2):
                raise TakxFormatError("R8.52", "truncated subframe lengths")
            acc = 0
            for _ in range(n_sf - 1):
                sl = r.read_u16("R8.52", "truncated subframe length")
                if sl == 0 or acc + sl >= n_samples:
                    raise TakxFormatError("R8.53", f"invalid subframe length {sl}")
                cm.sf_lens.append(sl)
                acc += sl
            cm.sf_lens.append(n_samples - acc)

        pos = 0
        for sl in cm.sf_lens:
            cm.sf_params.append(_parse_subframe_params(r, pos, sl))
            pos += sl

        res_len = r.read_u32("R8.63", "truncated channel residual length")
        res_bytes = r.read_bytes(res_len, "R8.63", "truncated channel residual payload")
        p_ch = parent_of[ch]
        par_final = planar[p_ch] if (p_ch >= 0 and not ch_meta[p_ch].all_zero) else None
        decoded = decode_residuals(res_bytes, n_samples, par_final)
        for v in decoded:
            check_safety(v, "decoded residual")
        planar[ch] = decoded

    # Step A: Invert Stage 4 (NLMS / Cascaded Huber-NLMS) in ch_order
    for ch in ch_order:
        cm = ch_meta[ch]
        if cm.all_zero:
            continue
        p_ch = parent_of[ch]
        par_lpc = planar[p_ch] if (p_ch >= 0 and not ch_meta[p_ch].all_zero) else None
        if not cm.ext_v21:
            if cm.nlms_mode != 0:
                planar[ch] = run_nlms_legacy(planar[ch], cm.nlms_mode, cm.nlms_shift, par_lpc)
        elif cm.huber_stages:
            buf = planar[ch]
            for st in reversed(cm.huber_stages):
                buf = run_huber_nlms(buf, st, par_lpc)
            planar[ch] = buf

    # Step B: Invert Post-LPC residual cross-channel FIR
    if post_edge is not None:
        apply_edge_fir_range(planar[post_edge.parent], planar[post_edge.child], n_samples, 0, n_samples, post_edge, True)

    # Step C: Per-channel temporal subframes, pre_diff, and extra_wb
    for ch in range(channels):
        cm = ch_meta[ch]
        if cm.all_zero:
            continue
        dst = planar[ch]
        pos = 0
        for sl, sp in zip(cm.sf_lens, cm.sf_params):
            # Stage 3: Sparse LPC
            if sp.has_sparse:
                k_sp = len(sp.sp_lags)
                for i in range(sl):
                    s = 512
                    gi = pos + i
                    for k in range(k_sp):
                        lag = sp.sp_lags[k]
                        if i >= lag:
                            s += sp.sp_taps[k] * dst[gi - lag]
                    dst[gi] = check_safety(dst[gi] + (s >> 10), "sparse LPC")
            # Stage 2: LTP Pitch
            if sp.has_ltp:
                lag = sp.pitch_lag
                p0, p1, p2 = sp.pitch_taps
                for i in range(lag + 1, sl):
                    gi = pos + i
                    pred = (p0 * dst[gi - lag + 1] + p1 * dst[gi - lag] + p2 * dst[gi - lag - 1] + 512) >> 10
                    dst[gi] = check_safety(dst[gi] + pred, "LTP pitch")
            # Stage 1: Dense LPC (exact arbitrary-precision accumulation per §3.5 Step C)
            order = len(sp.c_rev32)
            if order > 0:
                rshift = sp.qbits - sp.dshift
                bias = 4096 if sp.qbits == 13 else (1 << (sp.qbits - sp.dshift - 1))
                dsh = sp.dshift
                # Warmup samples
                warm_end = min(pos + sl, order)
                for gi in range(pos, warm_end):
                    if gi == 0:
                        continue
                    if gi < len(sp.prog_rev) and sp.prog_rev[gi]:
                        pr = sp.prog_rev[gi]
                        acc = bias
                        for j in range(gi):
                            acc += pr[j] * (dst[j] >> dsh)
                        pred = acc >> rshift
                    else:
                        pred = dst[gi - 1]
                    if cm.clamp_active:
                        pred = clamp(pred, cm.clamp_lo, cm.clamp_hi)
                    dst[gi] = check_safety(dst[gi] + pred, "dense LPC warmup")
                # Main body
                body_start = max(pos, order)
                c_rev = sp.c_rev32
                for gi in range(body_start, pos + sl):
                    acc = bias
                    base = gi - order
                    for j in range(order):
                        acc += c_rev[j] * (dst[base + j] >> dsh)
                    pred = acc >> rshift
                    if cm.clamp_active:
                        pred = clamp(pred, cm.clamp_lo, cm.clamp_hi)
                    dst[gi] = check_safety(dst[gi] + pred, "dense LPC")
            pos += sl

        if cm.pre_diff:
            for i in range(1, n_samples):
                dst[i] = check_safety(dst[i - 1] + dst[i], "pre_diff")
        if cm.extra_wb > 0:
            wb_lim = K_SAFETY_LIMIT >> cm.extra_wb
            for i in range(n_samples):
                v = dst[i]
                if v > wb_lim or v < -wb_lim:
                    raise TakxFormatError("R8.65", "extra wasted-bit shift overflow")
                dst[i] = v << cm.extra_wb

    # Step D: Invert multichannel decorrelation, frame_diff, common_wb
    if decorr_type == 1:
        for i in range(n_samples):
            planar[1][i] = check_safety(planar[1][i] + planar[0][i], "L-S decorr")
    elif decorr_type == 2:
        for i in range(n_samples):
            planar[0][i] = check_safety(planar[0][i] + planar[1][i], "R-S decorr")
    elif decorr_type == 3:
        for i in range(n_samples):
            m, s = planar[0][i], planar[1][i]
            rv = m - (s >> 1)
            lv = rv + s
            planar[0][i] = check_safety(lv, "M-S decorr L")
            planar[1][i] = check_safety(rv, "M-S decorr R")
    elif decorr_type == 4:
        for e in forest_edges:
            apply_edge_fir_range(planar[e.parent], planar[e.child], n_samples, 0, n_samples, e, True)
    elif decorr_type == 5:
        for e in forest_edges:
            apply_edge_fir_range(planar[e.parent], planar[e.child], n_samples, 0, n_samples, e, True)
        for i in range(n_samples):
            m, s = planar[0][i], planar[1][i]
            rv = m - (s >> 1)
            lv = rv + s
            planar[0][i] = check_safety(lv, "M-S FIR decorr L")
            planar[1][i] = check_safety(rv, "M-S FIR decorr R")
    elif decorr_type == 6:
        m2 = planar[0]
        s1 = planar[1]
        apply_edge_fir_range(m2, s1, n_samples, 0, n_samples, forest_edges[2], True)
        rv = m2
        apply_edge_fir_range(s1, rv, n_samples, 0, n_samples, forest_edges[1], False)
        lv = s1
        apply_edge_fir_range(rv, lv, n_samples, 0, n_samples, forest_edges[0], True)
        planar[0] = lv
        planar[1] = rv
    elif decorr_type == 7:
        b_cnt = len(forest_edges)
        blen = (n_samples + b_cnt - 1) // b_cnt
        mv, sv = planar[0], planar[1]
        for b, eb in enumerate(forest_edges):
            if eb.n_taps == 0:
                continue
            s0 = b * blen
            s1 = min(n_samples, s0 + blen)
            if s0 < s1:
                apply_edge_fir_range(mv, sv, n_samples, s0, s1, eb, True)
        for i in range(n_samples):
            m, s = mv[i], sv[i]
            rv = m - (s >> 1)
            lv = rv + s
            planar[0][i] = check_safety(lv, "mode 7 M-S L")
            planar[1][i] = check_safety(rv, "mode 7 M-S R")

    for _ in range(frame_diff):
        for ch in range(channels):
            dst = planar[ch]
            for i in range(1, n_samples):
                dst[i] = check_safety(dst[i - 1] + dst[i], "frame_diff")

    if common_wb > 0:
        wb_lim = K_SAFETY_LIMIT >> common_wb
        for ch in range(channels):
            dst = planar[ch]
            for i in range(n_samples):
                v = dst[i]
                if v > wb_lim or v < -wb_lim:
                    raise TakxFormatError("R8.65", "common wasted-bit shift overflow")
                dst[i] = v << common_wb

    return planar


# ---------------------------------------------------------------------------
# §5 IEEE-754 Bit-Exact Float32 and Float64 Frame Decoders
# ---------------------------------------------------------------------------
def _double_to_f32_bits(val: float) -> int:
    try:
        return struct.unpack("<I", struct.pack("<f", val))[0]
    except OverflowError:
        return 0x7F800000 if val > 0.0 else 0xFF800000


def _double_to_f64_bits(val: float) -> int:
    return struct.unpack("<Q", struct.pack("<d", val))[0]


def decode_float32_frame(payload: bytes, channels: int, n_samples: int) -> List[List[int]]:
    r = ByteReader(payload)
    if r.remaining() == 0:
        raise TakxFormatError("R8.77", "empty float32 frame")
    mode = r.read_u8("R8.77", "empty float32 frame")
    if mode == 0x00:
        return [[0] * n_samples for _ in range(channels)]
    if mode != 0x02:
        raise TakxFormatError("R8.77", f"unknown float32 frame mode 0x{mode:02x}")
    if not r.has(5):
        raise TakxFormatError("R8.79", "truncated float32 header")
    exp_shift = r.read_i8("R8.79", "truncated float32 exp_shift")
    if exp_shift < -64 or exp_shift > 64:
        raise TakxFormatError("R8.78", f"invalid float32 exp_shift {exp_shift}")
    int_len = r.read_u32("R8.79", "truncated float32 int_len")
    int_bytes = r.read_bytes(int_len, "R8.79", "truncated float32 integer layer")
    q_planar = decode_int_frame(int_bytes, channels, n_samples)

    inv_scale = math.ldexp(1.0, -exp_shift)
    implied_ref_exp = 127 + (23 - exp_shift)
    out = [[0] * n_samples for _ in range(channels)]

    for ch in range(channels):
        mant_tz = r.read_u8("R8.80", "truncated float32 mant_tz")
        qv = q_planar[ch]
        dst = out[ch]
        if mant_tz == 24:
            for i in range(n_samples):
                dst[i] = _double_to_f32_bits(float(qv[i]) * inv_scale)
            continue
        if mant_tz > 24:
            raise TakxFormatError("R8.80", f"invalid float32 mant_tz {mant_tz}")
        tail_len = r.read_u32("R8.81", "truncated float32 tail_len")
        tail_bytes = r.read_bytes(tail_len, "R8.81", "truncated float32 tail body")
        tbr = FastBitReader(tail_bytes, "R8.81", "truncated float32 mantissa tail bitstream")
        hi_len = r.read_u32("R8.81", "truncated float32 hi_len")
        hi_bytes = r.read_bytes(hi_len, "R8.81", "truncated float32 hi body")
        hi_buf = decode_residuals(hi_bytes, n_samples)

        for i in range(n_samples):
            q = qv[i]
            rbits = _double_to_f32_bits(float(q) * inv_scale)
            ki = 0 if q == 0 else clamp(implied_ref_exp - ((rbits >> 23) & 0xFF) - mant_tz, 0, 23)
            lo = tbr.read_bits(ki) if ki > 0 else 0
            d_sh = ((as_u32(as_i32(hi_buf[i])) << ki) | lo) & U32_MASK
            dst[i] = (rbits + ((d_sh << mant_tz) & U32_MASK)) & U32_MASK
    return out


def decode_float64_frame(payload: bytes, channels: int, n_samples: int) -> List[List[int]]:
    r = ByteReader(payload)
    if r.remaining() == 0:
        raise TakxFormatError("R8.77", "empty float64 frame")
    mode = r.read_u8("R8.77", "empty float64 frame")
    if mode == 0x00:
        return [[0] * n_samples for _ in range(channels)]
    if mode != 0x01:
        raise TakxFormatError("R8.77", f"unknown float64 frame mode 0x{mode:02x}")
    if not r.has(5):
        raise TakxFormatError("R8.79", "truncated float64 header")
    exp_shift = r.read_i8("R8.79", "truncated float64 exp_shift")
    if exp_shift < -80 or exp_shift > 80:
        raise TakxFormatError("R8.78", f"invalid float64 exp_shift {exp_shift}")
    int_len = r.read_u32("R8.79", "truncated float64 int_len")
    int_bytes = r.read_bytes(int_len, "R8.79", "truncated float64 integer layer")
    q_planar = decode_int_frame(int_bytes, channels, n_samples)

    inv_scale = math.ldexp(1.0, -exp_shift)
    implied_ref_exp = 1023 + (27 - exp_shift)
    out = [[0] * n_samples for _ in range(channels)]

    for ch in range(channels):
        mant_tz = r.read_u8("R8.80", "truncated float64 mant_tz")
        qv = q_planar[ch]
        dst = out[ch]
        if mant_tz == 53:
            for i in range(n_samples):
                dst[i] = _double_to_f64_bits(float(qv[i]) * inv_scale)
            continue
        if mant_tz > 53:
            raise TakxFormatError("R8.80", f"invalid float64 mant_tz {mant_tz}")
        tail_len = r.read_u32("R8.81", "truncated float64 tail_len")
        tail_bytes = r.read_bytes(tail_len, "R8.81", "truncated float64 tail body")
        tbr = FastBitReader(tail_bytes, "R8.81", "truncated float64 mantissa tail bitstream")
        hi_len = r.read_u32("R8.81", "truncated float64 hi_len")
        hi_bytes = r.read_bytes(hi_len, "R8.81", "truncated float64 hi body")
        hi_buf = decode_residuals(hi_bytes, n_samples)

        for i in range(n_samples):
            q = qv[i]
            rbits = _double_to_f64_bits(float(q) * inv_scale)
            ki = 0 if q == 0 else clamp(25 + (implied_ref_exp - ((rbits >> 52) & 0x7FF)) - mant_tz, 0, 52)
            lo = tbr.read_bits(ki) if ki > 0 else 0
            d_sh = ((as_u64(hi_buf[i]) << ki) | lo) & U64_MASK
            dst[i] = (rbits + ((d_sh << mant_tz) & U64_MASK)) & U64_MASK
    return out


# ---------------------------------------------------------------------------
# §2 & §6 Container, Metadata, WAV Synthesis, Hybrid Sidecar, and --seek
# ---------------------------------------------------------------------------
@dataclass
class StreamHeader:
    version: int
    flags: int
    sample_format: int
    bits_per_sample: int
    sample_rate: int
    channels: int
    channel_mask: int
    total_samples: int
    lossy_quality: int


@dataclass
class StreamFooter:
    total_samples: int
    total_frames: int
    seek_table_offset: int
    md5: bytes


@dataclass
class CorrHeader:
    orig_format: int
    orig_bps: int
    flags: int
    sample_rate: int
    channels: int
    total_samples: int
    lossy_md5: bytes
    orig_md5: bytes


@dataclass
class CorrFooter:
    total_samples: int
    total_frames: int
    seek_table_offset: int
    lossy_md5: bytes
    orig_md5: bytes


@dataclass
class SeekEntry:
    start_sample: int
    file_offset: int
    n_samples: int


@dataclass
class DecodeResult:
    header: StreamHeader
    wav_bytes: bytes
    pcm_bytes: bytes
    decoded_samples: int
    decoded_frames: int
    tags: Dict[str, str]
    md5_hex: str


def parse_header(buf: bytes) -> StreamHeader:
    if len(buf) < K_HEADER_SIZE:
        raise TakxFormatError("R8.1", "truncated stream header")
    if buf[:4] != b"TKX2":
        raise TakxFormatError("R8.2", f"invalid magic {buf[:4]!r} (expected TKX2)")
    stored_crc = struct.unpack("<I", buf[30:34])[0]
    if crc32_ieee(buf[:30]) != stored_crc:
        raise TakxFormatError("R8.3", "header CRC-32 mismatch")
    version, flags, fmt, bps = buf[4], buf[5], buf[6], buf[7]
    if version != 2:
        raise TakxFormatError("R8.4", f"unsupported version {version}")
    if flags & 0xC0:
        raise TakxFormatError("R8.5", "unknown reserved header flags")
    lossy_q = buf[26]
    if (flags & FLAG_LOSSY) and lossy_q > 5:
        raise TakxFormatError("R8.10", f"invalid lossy quality {lossy_q}")
    if fmt > 5:
        raise TakxFormatError("R8.6", f"unknown sample format {fmt}")
    if bps != FMT_BPS[fmt]:
        raise TakxFormatError("R8.7", f"bits_per_sample {bps} mismatch for format {fmt}")
    sr, ch, ch_mask, total_s = struct.unpack("<IHIQ", buf[8:26])
    if ch < 1 or ch > 32:
        raise TakxFormatError("R8.8", f"channels {ch} out of range 1..32")
    if sr < 1 or sr > 768000:
        raise TakxFormatError("R8.9", f"sample rate {sr} out of range 1..768000")
    return StreamHeader(version, flags, fmt, bps, sr, ch, ch_mask, total_s, lossy_q)


def parse_footer(buf: bytes) -> StreamFooter:
    if len(buf) < K_FOOTER_SIZE:
        raise TakxFormatError("R8.21", "truncated stream footer")
    if buf[0] != CHUNK_FOOTER or buf[45:49] != b"2XKT":
        raise TakxFormatError("R8.22", "invalid stream footer magic")
    stored_crc = struct.unpack("<I", buf[41:45])[0]
    if crc32_ieee(buf[:41]) != stored_crc:
        raise TakxFormatError("R8.23", "footer CRC-32 mismatch")
    ts, tf, sto = struct.unpack("<QQQ", buf[1:25])
    return StreamFooter(ts, tf, sto, bytes(buf[25:41]))


def parse_corr_header(buf: bytes) -> CorrHeader:
    if len(buf) < K_CORR_HEADER_SIZE:
        raise TakxFormatError("R8.82", "truncated .takxc header")
    if buf[:4] != b"TKXC":
        raise TakxFormatError("R8.82", "invalid .takxc magic (expected TKXC)")
    stored_crc = struct.unpack("<I", buf[58:62])[0]
    if crc32_ieee(buf[:58]) != stored_crc:
        raise TakxFormatError("R8.83", ".takxc header CRC-32 mismatch")
    ver, fmt, bps, flags = buf[4], buf[5], buf[6], buf[7]
    if ver != 2 or fmt > 5:
        raise TakxFormatError("R8.84", "unsupported .takxc version or format")
    sr, ch, ts = struct.unpack("<IHQ", buf[8:22])
    if bps != FMT_BPS[fmt] or ch < 1 or ch > 32 or sr < 1 or sr > 768000:
        raise TakxFormatError("R8.84", "invalid .takxc audio parameters")
    return CorrHeader(fmt, bps, flags, sr, ch, ts, bytes(buf[22:38]), bytes(buf[38:54]))


def parse_corr_footer(buf: bytes) -> CorrFooter:
    if len(buf) < K_CORR_FOOTER_SIZE:
        raise TakxFormatError("R8.91", "truncated .takxc footer")
    if buf[0] != CHUNK_FOOTER or buf[61:65] != b"CXKT":
        raise TakxFormatError("R8.92", "invalid .takxc footer magic")
    stored_crc = struct.unpack("<I", buf[57:61])[0]
    if crc32_ieee(buf[:57]) != stored_crc:
        raise TakxFormatError("R8.92", ".takxc footer CRC-32 mismatch")
    ts, tf, sto = struct.unpack("<QQQ", buf[1:25])
    return CorrFooter(ts, tf, sto, bytes(buf[25:41]), bytes(buf[41:57]))


def parse_wave_meta(payload: bytes, rule: str = "R8.15") -> Tuple[bytes, bytes]:
    if len(payload) < 16:
        raise TakxFormatError(rule, "truncated WaveMeta header")
    hlen, tlen = struct.unpack("<QQ", payload[:16])
    rem = len(payload) - 16
    if hlen > rem or tlen != rem - hlen:
        raise TakxFormatError(rule, "malformed WaveMeta head_len/tail_len")
    return payload[16 : 16 + hlen], payload[16 + hlen :]


def parse_tags(payload: bytes) -> Dict[str, str]:
    r = ByteReader(payload)
    count = r.read_u32("R8.16", "truncated TagMeta count")
    if count > 65536:
        raise TakxFormatError("R8.16", f"excessive tag count {count}")
    tags: Dict[str, str] = {}
    for _ in range(count):
        if not r.has(8):
            raise TakxFormatError("R8.16", "truncated TagMeta entry")
        klen = r.read_u32("R8.16", "truncated tag key_len")
        vlen = r.read_u32("R8.16", "truncated tag val_len")
        if klen == 0 or klen > (1 << 20) or vlen > (16 << 20) or klen > r.remaining() or vlen > r.remaining() - klen:
            raise TakxFormatError("R8.16", "invalid tag entry lengths")
        k = r.read_bytes(klen, "R8.16", "truncated tag key").decode("utf-8", errors="surrogateescape")
        v = r.read_bytes(vlen, "R8.16", "truncated tag val").decode("utf-8", errors="surrogateescape")
        tags[k] = v
    if r.remaining() != 0:
        raise TakxFormatError("R8.16", "trailing garbage in TagMeta")
    return tags


def parse_seek_table(payload: bytes) -> List[SeekEntry]:
    if len(payload) < 4:
        raise TakxFormatError("R8.17", "truncated SeekTable header")
    count = struct.unpack("<I", payload[:4])[0]
    if count == 0:
        if len(payload) != 4:
            raise TakxFormatError("R8.17", "non-empty payload for empty SeekTable")
        return []
    if count > K_MAX_SEEK_ENTRIES or len(payload) != 12 + 6 * count:
        raise TakxFormatError("R8.17", f"invalid SeekTable count={count} len={len(payload)}")
    cur_off = struct.unpack("<Q", payload[4:12])[0]
    cur_sample = 0
    entries: List[SeekEntry] = []
    pos = 12
    for _ in range(count):
        delta, ns_m1 = struct.unpack("<IH", payload[pos : pos + 6])
        pos += 6
        cur_off += delta
        ns = ns_m1 + 1
        entries.append(SeekEntry(cur_sample, cur_off, ns))
        cur_sample += ns
    return entries


def build_wav_header(hdr: StreamHeader, num_samples: int) -> bytes:
    """Synthesize canonical RIFF WAVE or RF64 header matching §2.3."""
    bps_bytes = hdr.bits_per_sample // 8
    block_align = hdr.channels * bps_bytes
    data_bytes = num_samples * block_align
    byte_rate = (hdr.sample_rate * block_align) & U32_MASK
    is_float = hdr.sample_format in (FMT_FLOAT32, FMT_FLOAT64)
    extensible = (hdr.channels > 2) or (hdr.channel_mask != 0)
    fmt_sz = 40 if extensible else 16
    rf64 = data_bytes > 0xFFFFFF00
    riff_payload = 4 + (36 if rf64 else 0) + (8 + fmt_sz) + 8 + data_bytes

    out = bytearray()
    out += b"RF64" if rf64 else b"RIFF"
    out += struct.pack("<I", 0xFFFFFFFF if rf64 else (riff_payload & U32_MASK))
    out += b"WAVE"
    if rf64:
        out += b"ds64"
        out += struct.pack("<IQQQI", 28, riff_payload, data_bytes, num_samples, 0)
    out += b"fmt "
    out += struct.pack(
        "<IHHIIHH",
        fmt_sz,
        0xFFFE if extensible else (3 if is_float else 1),
        hdr.channels,
        hdr.sample_rate,
        byte_rate,
        block_align,
        hdr.bits_per_sample,
    )
    if extensible:
        guid = (
            b"\x03\x00\x00\x00\x00\x00\x10\x00\x80\x00\x00\xaa\x00\x38\x9b\x71"
            if is_float
            else b"\x01\x00\x00\x00\x00\x00\x10\x00\x80\x00\x00\xaa\x00\x38\x9b\x71"
        )
        out += struct.pack("<HHI", 22, hdr.bits_per_sample, hdr.channel_mask)
        out += guid
    out += b"data"
    out += struct.pack("<I", 0xFFFFFFFF if rf64 else (data_bytes & U32_MASK))
    return bytes(out)


def pack_pcm(fmt: int, channels: int, planar: List[List[int]], lo: int, count: int, rule: str = "R8.66") -> bytes:
    if count == 0:
        return b""
    out = bytearray()
    if fmt == FMT_INT8:
        bmin, bmax = INT_FMT_BOUNDS[fmt]
        for i in range(lo, lo + count):
            for ch in range(channels):
                v = planar[ch][i]
                if v < bmin or v > bmax:
                    raise TakxFormatError(rule, f"Int8 sample {v} out of range")
                out.append(v + 128)
    elif fmt == FMT_INT16:
        bmin, bmax = INT_FMT_BOUNDS[fmt]
        for i in range(lo, lo + count):
            for ch in range(channels):
                v = planar[ch][i]
                if v < bmin or v > bmax:
                    raise TakxFormatError(rule, f"Int16 sample {v} out of range")
                out += struct.pack("<h", v)
    elif fmt == FMT_INT24:
        bmin, bmax = INT_FMT_BOUNDS[fmt]
        for i in range(lo, lo + count):
            for ch in range(channels):
                v = planar[ch][i]
                if v < bmin or v > bmax:
                    raise TakxFormatError(rule, f"Int24 sample {v} out of range")
                u = v & 0xFFFFFF
                out.append(u & 0xFF)
                out.append((u >> 8) & 0xFF)
                out.append((u >> 16) & 0xFF)
    elif fmt == FMT_INT32:
        bmin, bmax = INT_FMT_BOUNDS[fmt]
        for i in range(lo, lo + count):
            for ch in range(channels):
                v = planar[ch][i]
                if v < bmin or v > bmax:
                    raise TakxFormatError(rule, f"Int32 sample {v} out of range")
                out += struct.pack("<i", v)
    elif fmt == FMT_FLOAT32:
        for i in range(lo, lo + count):
            for ch in range(channels):
                out += struct.pack("<I", planar[ch][i] & U32_MASK)
    else:
        for i in range(lo, lo + count):
            for ch in range(channels):
                out += struct.pack("<Q", planar[ch][i] & U64_MASK)
    return bytes(out)


def _apply_correction(fmt: int, corr_body: bytes, channels: int, n_samples: int, samples: List[List[int]]) -> None:
    if fmt in (FMT_INT8, FMT_INT16, FMT_INT24, FMT_INT32):
        diff = decode_int_frame(corr_body, channels, n_samples)
        for ch in range(channels):
            sc = samples[ch]
            dc = diff[ch]
            for i in range(n_samples):
                sc[i] += dc[i]
    elif fmt == FMT_FLOAT32:
        r = ByteReader(corr_body)
        for ch in range(channels):
            rlen = r.read_u32("R8.90", "truncated float32 correction channel len")
            rb = r.read_bytes(rlen, "R8.90", "truncated float32 correction channel body")
            diff = decode_residuals(rb, n_samples)
            sc = samples[ch]
            for i in range(n_samples):
                sc[i] = (sc[i] + as_u32(as_i32(diff[i]))) & U32_MASK
    else:
        r = ByteReader(corr_body)
        for ch in range(channels):
            rlen = r.read_u32("R8.90", "truncated float64 correction channel len")
            rb = r.read_bytes(rlen, "R8.90", "truncated float64 correction channel body")
            diff = decode_residuals(rb, n_samples)
            sc = samples[ch]
            for i in range(n_samples):
                sc[i] = (sc[i] + as_u64(diff[i])) & U64_MASK


def _decode_format_frame(fmt: int, body: bytes, channels: int, n_samples: int) -> List[List[int]]:
    if fmt == FMT_FLOAT32:
        return decode_float32_frame(body, channels, n_samples)
    if fmt == FMT_FLOAT64:
        return decode_float64_frame(body, channels, n_samples)
    return decode_int_frame(body, channels, n_samples)


def _bisect_seek_table(table: List[SeekEntry], target: int) -> Optional[SeekEntry]:
    lo, hi = 0, len(table)
    while lo < hi:
        mid = (lo + hi) // 2
        if target < table[mid].start_sample + table[mid].n_samples:
            hi = mid
        else:
            lo = mid + 1
    return table[lo] if lo < len(table) else None


def decode_takx_bytes(
    takx_data: bytes,
    corr_data: Optional[bytes] = None,
    seek_range: Optional[Tuple[int, Optional[int]]] = None,
    verify_md5: bool = True,
    restore_wave_meta: bool = True,
) -> DecodeResult:
    """Decode a complete .takx byte stream (optionally with .takxc and/or --seek)."""
    hdr = parse_header(takx_data[:K_HEADER_SIZE])
    chdr: Optional[CorrHeader] = None
    if corr_data is not None:
        chdr = parse_corr_header(corr_data[:K_CORR_HEADER_SIZE])
        if chdr.orig_format != hdr.sample_format or chdr.channels != hdr.channels or chdr.sample_rate != hdr.sample_rate:
            raise TakxFormatError("R8.85", ".takxc audio parameters do not match .takx")

    # ------------------------------------------------------------------
    # Random-Access Seek Path (§2.5)
    # ------------------------------------------------------------------
    if seek_range is not None:
        fsize = len(takx_data)
        if fsize < K_HEADER_SIZE + K_FOOTER_SIZE:
            raise TakxFormatError("R8.28", "truncated file (missing footer)")
        footer = parse_footer(takx_data[fsize - K_FOOTER_SIZE :])
        req_start, req_end = seek_range
        range_start = min(req_start, footer.total_samples)
        range_end = min(req_end, footer.total_samples) if req_end is not None else footer.total_samples
        if range_end < range_start:
            raise TakxFormatError("R8.27", "seek end_sample < start_sample")
        want_samples = range_end - range_start
        if want_samples == 0:
            wh = build_wav_header(hdr, 0)
            return DecodeResult(hdr, wh, b"", 0, 0, {}, hashlib.md5(b"").hexdigest())

        # Attempt SeekTable jump in main stream
        pos = K_HEADER_SIZE
        if (hdr.flags & FLAG_HAS_SEEK_TABLE) and footer.seek_table_offset >= K_HEADER_SIZE and fsize >= 13 and footer.seek_table_offset < fsize - 13:
            st_off = footer.seek_table_offset
            if takx_data[st_off] == CHUNK_SEEK_TABLE:
                st_len = struct.unpack("<Q", takx_data[st_off + 1 : st_off + 9])[0]
                if st_len <= K_MAX_FRAME_CHUNK and st_len <= fsize - st_off - 13:
                    st_body = takx_data[st_off + 9 : st_off + 9 + st_len]
                    st_crc = struct.unpack("<I", takx_data[st_off + 9 + st_len : st_off + 13 + st_len])[0]
                    if crc32_chunk(CHUNK_SEEK_TABLE, st_len, st_body) == st_crc:
                        try:
                            table = parse_seek_table(st_body)
                            if table:
                                entry = _bisect_seek_table(table, range_start)
                                pos = entry.file_offset if entry is not None else (fsize - K_FOOTER_SIZE)
                        except TakxFormatError:
                            pos = K_HEADER_SIZE

        cpos = K_CORR_HEADER_SIZE
        if corr_data is not None:
            cfsize = len(corr_data)
            if cfsize < K_CORR_HEADER_SIZE + K_CORR_FOOTER_SIZE:
                raise TakxFormatError("R8.91", "truncated .takxc file")
            cfooter = parse_corr_footer(corr_data[cfsize - K_CORR_FOOTER_SIZE :])
            has_nonzero_md5 = any(b != 0 for b in footer.md5)
            if ((hdr.flags & FLAG_HAS_MD5) or has_nonzero_md5) and cfooter.lossy_md5 != footer.md5:
                raise TakxFormatError("R8.94", ".takxc lossy MD5 mismatch during --seek")
            if (chdr.flags & FLAG_HAS_SEEK_TABLE) and cfooter.seek_table_offset >= K_CORR_HEADER_SIZE and cfsize >= 13 and cfooter.seek_table_offset < cfsize - 13:
                cst_off = cfooter.seek_table_offset
                if corr_data[cst_off] == CHUNK_SEEK_TABLE:
                    cst_len = struct.unpack("<Q", corr_data[cst_off + 1 : cst_off + 9])[0]
                    if cst_len <= K_MAX_FRAME_CHUNK and cst_len <= cfsize - cst_off - 13:
                        cst_body = corr_data[cst_off + 9 : cst_off + 9 + cst_len]
                        cst_crc = struct.unpack("<I", corr_data[cst_off + 9 + cst_len : cst_off + 13 + cst_len])[0]
                        if crc32_chunk(CHUNK_SEEK_TABLE, cst_len, cst_body) == cst_crc:
                            try:
                                ctable = parse_seek_table(cst_body)
                                centry = _bisect_seek_table(ctable, range_start)
                                if centry is not None:
                                    cpos = centry.file_offset
                            except TakxFormatError:
                                cpos = K_CORR_HEADER_SIZE

        mr = ByteReader(takx_data, pos)
        cr = ByteReader(corr_data, cpos) if corr_data is not None else None

        def read_seek_corr(exp_start: int, exp_n: int) -> bytes:
            assert cr is not None
            while True:
                if cr.remaining() == 0:
                    raise TakxFormatError("R8.88", ".takxc truncated before matching seek frame")
                ct = cr.read_u8("R8.88", "truncated .takxc chunk")
                if ct == CHUNK_FOOTER:
                    raise TakxFormatError("R8.88", ".takxc ended before matching seek frame")
                cplen = cr.read_u64("R8.87", "truncated .takxc chunk length")
                max_c = K_MAX_META_CHUNK if ct == CHUNK_WAVE_META else K_MAX_FRAME_CHUNK
                if cplen > max_c:
                    raise TakxFormatError("R8.87", "oversized .takxc chunk during --seek")
                if ct != CHUNK_CORR_FRAME:
                    if ct not in (CHUNK_WAVE_META, CHUNK_SEEK_TABLE, CHUNK_TAGS):
                        raise TakxFormatError("R8.87", f"unknown .takxc chunk type 0x{ct:02x}")
                    body = cr.read_bytes(cplen, "R8.87", "truncated .takxc skipped chunk")
                    ccrc = cr.read_u32("R8.87", "truncated .takxc skipped CRC")
                    if crc32_chunk(ct, cplen, body) != ccrc:
                        raise TakxFormatError("R8.87", ".takxc skipped chunk CRC mismatch")
                    continue
                body = cr.read_bytes(cplen, "R8.88", "truncated .takxc CorrFrame")
                ccrc = cr.read_u32("R8.87", "truncated .takxc CorrFrame CRC")
                if crc32_chunk(ct, cplen, body) != ccrc:
                    raise TakxFormatError("R8.87", ".takxc CorrFrame CRC mismatch")
                if cplen < 12:
                    raise TakxFormatError("R8.88", ".takxc CorrFrame < 12 bytes")
                cs, cn = struct.unpack("<QI", body[:12])
                if cs + cn <= range_start:
                    continue
                if cs != exp_start or cn != exp_n:
                    raise TakxFormatError("R8.89", ".takxc frame alignment mismatch")
                return body[12:]

        pcm_out = bytearray()
        decoded_samples = 0
        decoded_frames = 0
        started = False
        expected_next = 0
        while decoded_samples < want_samples:
            if mr.remaining() == 0:
                break
            ct = mr.read_u8("R8.11", "truncated chunk type")
            if ct == CHUNK_FOOTER:
                break
            plen = mr.read_u64("R8.11", "truncated chunk length")
            max_c = K_MAX_META_CHUNK if ct == CHUNK_WAVE_META else K_MAX_FRAME_CHUNK
            if plen > max_c:
                raise TakxFormatError("R8.29", "oversized chunk during --seek")
            if ct != CHUNK_AUDIO_FRAME:
                if ct not in (CHUNK_WAVE_META, CHUNK_SEEK_TABLE, CHUNK_TAGS):
                    raise TakxFormatError("R8.29", f"unknown chunk type 0x{ct:02x} during --seek")
                body = mr.read_bytes(plen, "R8.29", "truncated skipped chunk")
                crc = mr.read_u32("R8.29", "truncated skipped CRC")
                if crc32_chunk(ct, plen, body) != crc:
                    raise TakxFormatError("R8.29", "skipped chunk CRC mismatch during --seek")
                continue
            body = mr.read_bytes(plen, "R8.11", "truncated audio frame")
            crc = mr.read_u32("R8.11", "truncated audio frame CRC")
            if crc32_chunk(ct, plen, body) != crc:
                raise TakxFormatError("R8.13", "audio frame CRC-32 mismatch")
            if plen < 12:
                raise TakxFormatError("R8.18", "audio frame < 12 bytes")
            f_start, f_n = struct.unpack("<QI", body[:12])
            if f_n == 0 or f_n > K_MAX_FRAME_SAMPLES:
                raise TakxFormatError("R8.19", f"invalid frame n_samples {f_n}")
            f_end = f_start + f_n
            if f_end <= range_start:
                continue
            if not started:
                if f_start > range_start:
                    raise TakxFormatError("R8.30", "first seek frame starts after range_start")
                started = True
                expected_next = f_start
            if f_start != expected_next:
                raise TakxFormatError("R8.31", "non-contiguous frame during --seek")
            expected_next = f_end
            if f_start >= range_end:
                break

            samples = _decode_format_frame(hdr.sample_format, body[12:], hdr.channels, f_n)
            if corr_data is not None:
                cbody = read_seek_corr(f_start, f_n)
                _apply_correction(hdr.sample_format, cbody, hdr.channels, f_n, samples)
            sl_lo = max(f_start, range_start) - f_start
            sl_hi = min(f_end, range_end) - f_start
            pcm_out += pack_pcm(
                hdr.sample_format, hdr.channels, samples, sl_lo, sl_hi - sl_lo, "R8.96" if corr_data else "R8.66"
            )
            decoded_samples += sl_hi - sl_lo
            decoded_frames += 1

        if decoded_samples != want_samples:
            raise TakxFormatError("R8.32", f"seek range produced {decoded_samples} != {want_samples} samples")
        wh = build_wav_header(hdr, decoded_samples)
        pcm_b = bytes(pcm_out)
        return DecodeResult(hdr, wh + pcm_b, pcm_b, decoded_samples, decoded_frames, {}, hashlib.md5(pcm_b).hexdigest())

    # ------------------------------------------------------------------
    # Full Sequential Decode Path (§7)
    # ------------------------------------------------------------------
    mr = ByteReader(takx_data, K_HEADER_SIZE)
    cr = ByteReader(corr_data, K_CORR_HEADER_SIZE) if corr_data is not None else None
    corr_wave_head: Optional[bytes] = None
    corr_wave_tail: Optional[bytes] = None

    if cr is not None:
        while cr.remaining() > 0 and cr.data[cr.pos] == CHUNK_WAVE_META:
            ct = cr.read_u8("R8.86", "truncated .takxc WaveMeta")
            cplen = cr.read_u64("R8.86", "truncated .takxc WaveMeta len")
            if cplen < 16 or cplen > K_MAX_META_CHUNK:
                raise TakxFormatError("R8.86", "invalid .takxc WaveMeta size")
            cbody = cr.read_bytes(cplen, "R8.86", "truncated .takxc WaveMeta body")
            ccrc = cr.read_u32("R8.86", "truncated .takxc WaveMeta CRC")
            if crc32_chunk(ct, cplen, cbody) != ccrc:
                raise TakxFormatError("R8.86", ".takxc WaveMeta CRC mismatch")
            corr_wave_head, corr_wave_tail = parse_wave_meta(cbody, "R8.86")

    def read_seq_corr(exp_start: int, exp_n: int) -> bytes:
        assert cr is not None
        while True:
            if cr.remaining() == 0:
                raise TakxFormatError("R8.88", ".takxc truncated before matching frame")
            ct = cr.read_u8("R8.88", "truncated .takxc chunk")
            if ct == CHUNK_FOOTER:
                raise TakxFormatError("R8.88", ".takxc ended before matching frame")
            cplen = cr.read_u64("R8.87", "truncated .takxc chunk length")
            max_c = K_MAX_META_CHUNK if ct == CHUNK_WAVE_META else K_MAX_FRAME_CHUNK
            if cplen > max_c:
                raise TakxFormatError("R8.87", "oversized .takxc chunk")
            body = cr.read_bytes(cplen, "R8.87", "truncated .takxc chunk body")
            ccrc = cr.read_u32("R8.87", "truncated .takxc chunk CRC")
            if ct != CHUNK_CORR_FRAME:
                if ct not in (CHUNK_WAVE_META, CHUNK_SEEK_TABLE, CHUNK_TAGS):
                    raise TakxFormatError("R8.87", f"unknown .takxc chunk type 0x{ct:02x}")
                if crc32_chunk(ct, cplen, body) != ccrc:
                    raise TakxFormatError("R8.87", ".takxc chunk CRC mismatch")
                if ct == CHUNK_WAVE_META:
                    parse_wave_meta(body, "R8.86")
                elif ct == CHUNK_TAGS:
                    parse_tags(body)
                elif ct == CHUNK_SEEK_TABLE:
                    parse_seek_table(body)
                continue
            if crc32_chunk(CHUNK_CORR_FRAME, cplen, body) != ccrc:
                raise TakxFormatError("R8.87", ".takxc CorrFrame CRC mismatch")
            if cplen < 12:
                raise TakxFormatError("R8.88", ".takxc CorrFrame < 12 bytes")
            cs, cn = struct.unpack("<QI", body[:12])
            if cs != exp_start or cn != exp_n:
                raise TakxFormatError("R8.89", ".takxc frame alignment mismatch")
            return body[12:]

    main_wave_head: Optional[bytes] = None
    main_wave_tail: Optional[bytes] = None
    tags: Dict[str, str] = {}
    pcm_out = bytearray()
    md5_main = hashlib.md5()
    md5_restored = hashlib.md5()
    expected_sample = 0
    decoded_frames = 0
    footer: Optional[StreamFooter] = None

    while mr.remaining() > 0:
        ct = mr.read_u8("R8.11", "truncated chunk type")
        if ct == CHUNK_FOOTER:
            fbytes = bytes([CHUNK_FOOTER]) + mr.read_bytes(K_FOOTER_SIZE - 1, "R8.21", "truncated stream footer")
            footer = parse_footer(fbytes)
            break
        plen = mr.read_u64("R8.11", "truncated chunk length")
        max_c = K_MAX_META_CHUNK if ct == CHUNK_WAVE_META else K_MAX_FRAME_CHUNK
        if plen > max_c:
            raise TakxFormatError("R8.12", f"chunk length {plen} exceeds cap {max_c}")
        payload = mr.read_bytes(plen, "R8.11", "truncated chunk body")
        stored_crc = mr.read_u32("R8.11", "truncated chunk CRC")
        if crc32_chunk(ct, plen, payload) != stored_crc:
            raise TakxFormatError("R8.13", "chunk CRC-32 mismatch")

        if ct == CHUNK_WAVE_META:
            h, t = parse_wave_meta(payload, "R8.15")
            if decoded_frames == 0:
                main_wave_head, main_wave_tail = h, t
        elif ct == CHUNK_TAGS:
            tags.update(parse_tags(payload))
            if len(tags) > 65536 or sum(len(k.encode("utf-8")) + len(v.encode("utf-8")) for k, v in tags.items()) > K_MAX_FRAME_CHUNK:
                raise TakxFormatError("R8.16", "cumulative TagMeta exceeds 65536 entries or 64 MiB")
        elif ct == CHUNK_SEEK_TABLE:
            parse_seek_table(payload)
        elif ct == CHUNK_AUDIO_FRAME:
            if plen < 12:
                raise TakxFormatError("R8.18", "audio frame chunk < 12 bytes")
            f_start, f_n = struct.unpack("<QI", payload[:12])
            if f_n == 0 or f_n > K_MAX_FRAME_SAMPLES:
                raise TakxFormatError("R8.19", f"invalid audio frame n_samples {f_n}")
            if f_start != expected_sample:
                raise TakxFormatError("R8.20", f"non-contiguous start_sample {f_start} != {expected_sample}")
            expected_sample += f_n
            decoded_frames += 1

            samples = _decode_format_frame(hdr.sample_format, payload[12:], hdr.channels, f_n)
            lossy_pcm = pack_pcm(hdr.sample_format, hdr.channels, samples, 0, f_n, "R8.66")
            if cr is not None:
                cbody = read_seq_corr(f_start, f_n)
                _apply_correction(hdr.sample_format, cbody, hdr.channels, f_n, samples)
                final_pcm = pack_pcm(hdr.sample_format, hdr.channels, samples, 0, f_n, "R8.96")
                md5_main.update(lossy_pcm)
                md5_restored.update(final_pcm)
            else:
                final_pcm = lossy_pcm
                if verify_md5 and (hdr.flags & FLAG_HAS_MD5):
                    md5_main.update(final_pcm)
            pcm_out += final_pcm
        else:
            raise TakxFormatError("R8.14", f"unknown container chunk type 0x{ct:02x}")

    if footer is None:
        raise TakxFormatError("R8.21", "stream truncated before footer")
    if expected_sample != footer.total_samples:
        raise TakxFormatError("R8.24", f"decoded samples {expected_sample} != footer {footer.total_samples}")
    if decoded_frames != footer.total_frames:
        raise TakxFormatError("R8.25", f"decoded frames {decoded_frames} != footer {footer.total_frames}")

    if cr is not None:
        cfooter: Optional[CorrFooter] = None
        while cr.remaining() > 0:
            ct = cr.read_u8("R8.91", "truncated .takxc trailing chunk")
            if ct == CHUNK_FOOTER:
                cfbytes = bytes([CHUNK_FOOTER]) + cr.read_bytes(K_CORR_FOOTER_SIZE - 1, "R8.91", "truncated .takxc footer")
                cfooter = parse_corr_footer(cfbytes)
                break
            cplen = cr.read_u64("R8.87", "truncated .takxc trailing len")
            max_c = K_MAX_META_CHUNK if ct == CHUNK_WAVE_META else K_MAX_FRAME_CHUNK
            if cplen > max_c:
                raise TakxFormatError("R8.87", "oversized .takxc trailing chunk")
            if ct not in (CHUNK_WAVE_META, CHUNK_SEEK_TABLE, CHUNK_TAGS):
                raise TakxFormatError("R8.87", f"unknown .takxc trailing chunk type 0x{ct:02x}")
            cbody = cr.read_bytes(cplen, "R8.87", "truncated .takxc trailing body")
            ccrc = cr.read_u32("R8.87", "truncated .takxc trailing CRC")
            if crc32_chunk(ct, cplen, cbody) != ccrc:
                raise TakxFormatError("R8.87", ".takxc trailing chunk CRC mismatch")
            if ct == CHUNK_WAVE_META:
                parse_wave_meta(cbody, "R8.86")
            elif ct == CHUNK_TAGS:
                parse_tags(cbody)
            elif ct == CHUNK_SEEK_TABLE:
                parse_seek_table(cbody)
        if cfooter is None:
            raise TakxFormatError("R8.91", ".takxc missing CXKT footer")
        if cfooter.total_samples != expected_sample or cfooter.total_frames != decoded_frames:
            raise TakxFormatError("R8.93", ".takxc footer sample/frame count mismatch")

        main_dig = md5_main.digest()
        if (hdr.flags & FLAG_HAS_MD5) and main_dig != footer.md5:
            raise TakxFormatError("R8.26", "PCM MD5 mismatch vs .takx footer")
        if main_dig != cfooter.lossy_md5:
            raise TakxFormatError("R8.94", ".takxc lossy MD5 mismatch")
        restored_dig = md5_restored.digest()
        if restored_dig != cfooter.orig_md5:
            raise TakxFormatError("R8.95", ".takxc orig MD5 mismatch")
        md5_hex = restored_dig.hex()
    else:
        if verify_md5 and (hdr.flags & FLAG_HAS_MD5):
            main_dig = md5_main.digest()
            if main_dig != footer.md5:
                raise TakxFormatError("R8.26", "PCM MD5 mismatch vs .takx footer")
            md5_hex = main_dig.hex()
        else:
            md5_hex = hashlib.md5(pcm_out).hexdigest()

    pcm_b = bytes(pcm_out)
    if cr is not None and restore_wave_meta and (chdr.flags & FLAG_EXACT_FILE) and corr_wave_head is not None:
        wav_bytes = corr_wave_head + pcm_b + (corr_wave_tail or b"")
    elif restore_wave_meta and (hdr.flags & FLAG_EXACT_FILE) and main_wave_head is not None:
        wav_bytes = main_wave_head + pcm_b + (main_wave_tail or b"")
    else:
        wav_bytes = build_wav_header(hdr, expected_sample) + pcm_b

    return DecodeResult(hdr, wav_bytes, pcm_b, expected_sample, decoded_frames, tags, md5_hex)


# ---------------------------------------------------------------------------
# Conformance Suite Self-Check & CLI
# ---------------------------------------------------------------------------
def run_conformance_check(conformance_dir: pathlib.Path) -> int:
    manifest_path = conformance_dir / "manifest.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    passed = 0
    failed = 0

    for vec in manifest["valid"]:
        name = vec["name"]
        takx_path = conformance_dir / vec["takx"]
        takx_bytes = takx_path.read_bytes()
        corr_path = conformance_dir / vec["takxc"] if "takxc" in vec else None
        corr_bytes = corr_path.read_bytes() if corr_path is not None else None
        seek_spec = None
        if "seek" in vec:
            s_str, e_str = vec["seek"].split(":", 1)
            seek_spec = (int(s_str), int(e_str) if e_str else None)

        try:
            res = decode_takx_bytes(takx_bytes, corr_bytes, seek_spec)
            got_sha = hashlib.sha256(res.wav_bytes).hexdigest()
            exp_sha = vec["expected_wav_sha256"]
            if got_sha != exp_sha:
                print(f"  [FAIL] valid/{name}: SHA-256 mismatch (got {got_sha[:16]}, exp {exp_sha[:16]})")
                failed += 1
            else:
                print(f"  [PASS] valid/{name} ({res.decoded_samples} samples, {res.decoded_frames} frames)")
                passed += 1

            if corr_bytes is not None and "expected_lossy_wav_sha256" in vec:
                res_lossy = decode_takx_bytes(takx_bytes, None, seek_spec)
                got_lsha = hashlib.sha256(res_lossy.wav_bytes).hexdigest()
                exp_lsha = vec["expected_lossy_wav_sha256"]
                if got_lsha != exp_lsha:
                    print(f"  [FAIL] valid/{name} (lossy): SHA-256 mismatch")
                    failed += 1
                else:
                    print(f"  [PASS] valid/{name} (lossy core)")
                    passed += 1

            if "seek_range" in vec and "expected_seek_pcm_sha256" in vec:
                s_str, e_str = vec["seek_range"].split(":", 1)
                sr = (int(s_str), int(e_str) if e_str else None)
                res_seek = decode_takx_bytes(takx_bytes, corr_bytes, sr)
                got_ssha = hashlib.sha256(res_seek.pcm_bytes).hexdigest()
                exp_ssha = vec["expected_seek_pcm_sha256"]
                if got_ssha != exp_ssha:
                    print(f"  [FAIL] valid/{name} (--seek={vec['seek_range']}): PCM SHA-256 mismatch")
                    failed += 1
                else:
                    print(f"  [PASS] valid/{name} (--seek={vec['seek_range']}, {res_seek.decoded_samples} samples)")
                    passed += 1
        except Exception as exc:
            print(f"  [FAIL] valid/{name}: unexpected error: {exc}")
            failed += 1

    for vec in manifest["invalid"]:
        name = vec["name"]
        takx_path = conformance_dir / vec["takx"]
        takx_bytes = takx_path.read_bytes()
        corr_bytes = (conformance_dir / vec["takxc"]).read_bytes() if "takxc" in vec else None
        seek_spec = None
        if "seek" in vec:
            s_str, e_str = vec["seek"].split(":", 1)
            seek_spec = (int(s_str), int(e_str) if e_str else None)
        exp_rule = vec.get("spec_rule")

        try:
            decode_takx_bytes(takx_bytes, corr_bytes, seek_spec)
            print(f"  [FAIL] invalid/{name}: accepted corrupt stream!")
            failed += 1
        except TakxFormatError as exc:
            if exp_rule and exc.rule != exp_rule:
                print(f"  [FAIL] invalid/{name}: expected rule {exp_rule}, got {exc.rule} ({exc.detail})")
                failed += 1
            else:
                print(f"  [PASS] invalid/{name} -> {exc}")
                passed += 1

    # Verify pinned v2.1.1 (31a6b3b) release vectors as well (N4 / PartB-Ref)
    v211_dir = conformance_dir / "v2_1_1"
    v211_manifest_path = v211_dir / "manifest.json"
    if not v211_manifest_path.is_file():
        print(f"  [FAIL] v2.1.1: pinned manifest missing at {v211_manifest_path}")
        failed += 1
    else:
        v211 = json.loads(v211_manifest_path.read_text(encoding="utf-8"))
        for vec in v211.get("valid", []):
            name = vec["name"]
            takx_bytes = (v211_dir / vec["takx"]).read_bytes()
            corr_bytes = (v211_dir / vec["takxc"]).read_bytes() if "takxc" in vec else None
            try:
                res = decode_takx_bytes(takx_bytes, corr_bytes, None)
                got_sha = hashlib.sha256(res.wav_bytes).hexdigest()
                if got_sha != vec["expected_wav_sha256"]:
                    print(f"  [FAIL] v2.1.1/valid/{name}: SHA-256 mismatch")
                    failed += 1
                else:
                    print(f"  [PASS] v2.1.1/valid/{name}")
                    passed += 1
                if corr_bytes is not None and "expected_lossy_wav_sha256" in vec:
                    res_l = decode_takx_bytes(takx_bytes, None, None)
                    if hashlib.sha256(res_l.wav_bytes).hexdigest() != vec["expected_lossy_wav_sha256"]:
                        print(f"  [FAIL] v2.1.1/valid/{name} (lossy): SHA-256 mismatch")
                        failed += 1
                    else:
                        print(f"  [PASS] v2.1.1/valid/{name} (lossy)")
                        passed += 1
                if "seek_range" in vec and "expected_seek_pcm_sha256" in vec:
                    s_str, e_str = vec["seek_range"].split(":", 1)
                    sr = (int(s_str), int(e_str) if e_str else None)
                    res_s = decode_takx_bytes(takx_bytes, corr_bytes, sr)
                    if hashlib.sha256(res_s.pcm_bytes).hexdigest() != vec["expected_seek_pcm_sha256"]:
                        print(f"  [FAIL] v2.1.1/valid/{name} (--seek={vec['seek_range']}): PCM SHA-256 mismatch")
                        failed += 1
                    else:
                        print(f"  [PASS] v2.1.1/valid/{name} (--seek={vec['seek_range']})")
                        passed += 1
            except Exception as exc:
                print(f"  [FAIL] v2.1.1/valid/{name}: unexpected error: {exc}")
                failed += 1
        for vec in v211.get("invalid", []):
            name = vec["name"]
            takx_bytes = (v211_dir / vec["takx"]).read_bytes()
            try:
                decode_takx_bytes(takx_bytes, None, None)
                print(f"  [FAIL] v2.1.1/invalid/{name}: accepted corrupt stream!")
                failed += 1
            except TakxFormatError as exc:
                print(f"  [PASS] v2.1.1/invalid/{name} -> {exc}")
                passed += 1

    print(f"SUMMARY [reference_decoder_conformance]: PASS={passed}, FAIL={failed}, TOTAL={passed + failed}")
    return 0 if failed == 0 else 1


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Independent TAK-X (TKX2/TKXC) reference decoder")
    ap.add_argument("input", nargs="?", help="Input .takx file")
    ap.add_argument("output", nargs="?", help="Output .wav file")
    ap.add_argument("--corr", help="Optional .takxc hybrid correction sidecar")
    ap.add_argument("--seek", help="Optional sample range START:END")
    ap.add_argument("--verify-only", action="store_true", help="Verify without writing output")
    ap.add_argument("--check-conformance", metavar="DIR", help="Verify all conformance vectors in DIR")
    args = ap.parse_args(argv)

    if args.check_conformance:
        return run_conformance_check(pathlib.Path(args.check_conformance))
    if not args.input:
        ap.error("input .takx file or --check-conformance DIR is required")

    seek_spec = None
    if args.seek:
        parts = args.seek.split(":", 1)
        seek_spec = (int(parts[0]), int(parts[1]) if len(parts) > 1 and parts[1] else None)

    in_path = pathlib.Path(args.input)
    corr_bytes = pathlib.Path(args.corr).read_bytes() if args.corr else None
    try:
        res = decode_takx_bytes(in_path.read_bytes(), corr_bytes, seek_spec)
    except TakxFormatError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    if not args.verify_only and args.output:
        pathlib.Path(args.output).write_bytes(res.wav_bytes)
    print(f"OK: decoded {res.decoded_samples} samples ({res.decoded_frames} frames), md5={res.md5_hex}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
