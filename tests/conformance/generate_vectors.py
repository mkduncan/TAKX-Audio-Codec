#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Generate comprehensive deterministic TAK-X conformance vectors and manifest.json.

Produces:
  1. Valid vectors covering all formats (Int8/16/24/32, Float32/64), presets,
     non-zero hybrid corrections (Int16, Float32, Float64, multi-frame seek),
     tags, empty SeekTable, zero-sample stream, and hand-crafted valid streams
     reaching every bitstream feature (residual Modes 0-5 incl. synthetic v2
     Mode 4 mod_mode 0/1/2 & row (3,15), Mode 5 shapes 0 & 3, decorr 0-7,
     post-LPC FIR, frame_diff 2, common_wb & extra_wb, sparse LPC, dshift,
     PARCOR grid 3, RangeClamp 1 & 2, legacy v2 NLMS modes 1-3 with saturated
     64-bit energy, Huber block size 4 / cross / leak, float mode 0x00 and
     mant_tz 24/53, Float64 sNaN, multi-frame floats).
  2. Invalid vectors covering every numbered mandatory rejection rule R8.1-R8.96
     in docs/TAKX_FORMAT.md §8, with CRCs repaired so the targeted check fires.

Every vector is immediately verified against BOTH the C++ `takc` binary AND the
independent Python reference decoder (`tests/reference_decoder.py`).

Usage:
    python tests/conformance/generate_vectors.py [--takc build/bin/takc.exe]
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple

ROOT = Path(__file__).resolve().parent.parent.parent
CONF_DIR = Path(__file__).resolve().parent
VEC_DIR = CONF_DIR / "vectors"
INV_DIR = CONF_DIR / "invalid"
PINNED_DIR = CONF_DIR / "v2_1_1"
MANIFEST_PATH = CONF_DIR / "manifest.json"

if str(ROOT / "tests") not in sys.path:
    sys.path.insert(0, str(ROOT / "tests"))
import reference_decoder as rd  # noqa: E402

GUID_PCM = bytes([
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71,
])
GUID_FLOAT = bytes([
    0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71,
])


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    return sha256_bytes(path.read_bytes())


def crc32_ieee(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def crc32_chunk(ctype: int, payload: bytes) -> int:
    c = zlib.crc32(struct.pack("<BQ", ctype & 0xFF, len(payload)))
    return zlib.crc32(payload, c) & 0xFFFFFFFF


class BitWriter:
    def __init__(self) -> None:
        self.buf = 0
        self.nbits = 0
        self.out = bytearray()

    def write_bits(self, val: int, n: int) -> None:
        if n == 0:
            return
        if n > 32:
            self.write_bits(val & 0xFFFFFFFF, 32)
            self.write_bits(val >> 32, n - 32)
            return
        self.buf |= (val & ((1 << n) - 1)) << self.nbits
        self.nbits += n
        while self.nbits >= 8:
            self.out.append(self.buf & 0xFF)
            self.buf >>= 8
            self.nbits -= 8

    def write_signed_bits(self, val: int, w: int) -> None:
        sign_bit = 1 << (w - 1)
        raw = (val + sign_bit) ^ sign_bit
        self.write_bits(raw, w)

    def finish(self) -> bytes:
        if self.nbits > 0:
            self.out.append(self.buf & 0xFF)
            self.buf = 0
            self.nbits = 0
        return bytes(self.out)


# ---------------------------------------------------------------------------
# Minimal Spec-Compliant Container & Residual Builders (for Hand-Crafted Vectors)
# ---------------------------------------------------------------------------
def build_wav(
    sample_rate: int,
    channels: int,
    bits_per_sample: int,
    pcm_bytes: bytes,
    is_float: bool = False,
    channel_mask: int = 0,
    extra_tail: bytes = b"",
) -> bytes:
    block_align = channels * (bits_per_sample // 8)
    byte_rate = sample_rate * block_align
    extensible = channels > 2 or channel_mask != 0
    if extensible:
        fmt_body = struct.pack(
            "<HHIIHHHHI16s",
            0xFFFE,
            channels,
            sample_rate,
            byte_rate,
            block_align,
            bits_per_sample,
            22,
            bits_per_sample,
            channel_mask,
            GUID_FLOAT if is_float else GUID_PCM,
        )
    else:
        fmt_body = struct.pack(
            "<HHIIHH",
            3 if is_float else 1,
            channels,
            sample_rate,
            byte_rate,
            block_align,
            bits_per_sample,
        )
    fmt_chunk = b"fmt " + struct.pack("<I", len(fmt_body)) + fmt_body
    data_chunk = b"data" + struct.pack("<I", len(pcm_bytes)) + pcm_bytes
    if len(pcm_bytes) & 1:
        data_chunk += b"\x00"
    body = b"WAVE" + fmt_chunk + data_chunk + extra_tail
    return b"RIFF" + struct.pack("<I", len(body)) + body


def make_header(
    fmt: int,
    sr: int,
    ch: int,
    total_samples: int,
    flags: int = rd.FLAG_HAS_MD5,
    lossy_q: int = 0,
    ch_mask: int = 0,
) -> bytes:
    bps = rd.FMT_BPS[fmt]
    head = bytearray(34)
    head[0:4] = b"TKX2"
    head[4] = 2
    head[5] = flags
    head[6] = fmt
    head[7] = bps
    struct.pack_into("<IHIQ", head, 8, sr, ch, ch_mask, total_samples)
    head[26] = lossy_q
    struct.pack_into("<I", head, 30, crc32_ieee(bytes(head[:30])))
    return bytes(head)


def make_chunk(ctype: int, payload: bytes) -> bytes:
    return struct.pack("<BQ", ctype, len(payload)) + payload + struct.pack("<I", crc32_chunk(ctype, payload))


def make_footer(total_samples: int, total_frames: int, md5_bytes: bytes, seek_off: int = 0) -> bytes:
    f = bytearray(49)
    f[0] = 0xFF
    struct.pack_into("<QQQ", f, 1, total_samples, total_frames, seek_off)
    f[25:41] = md5_bytes
    struct.pack_into("<I", f, 41, crc32_ieee(bytes(f[:41])))
    f[45:49] = b"2XKT"
    return bytes(f)


def pack_audio_frame(start_sample: int, n_samples: int, body: bytes) -> bytes:
    return make_chunk(rd.CHUNK_AUDIO_FRAME, struct.pack("<QI", start_sample, n_samples) + body)


def wrap_takx_frames(
    fmt: int,
    sr: int,
    ch: int,
    frames: Sequence[Tuple[int, bytes]],
    *,
    extra_chunks_before: Sequence[Tuple[int, bytes]] = (),
    include_empty_seek: bool = False,
    flags: int = rd.FLAG_HAS_MD5,
) -> Tuple[bytes, bytes]:
    """Assemble a complete valid TKX2 stream from frame bodies, computing exact MD5 via reference_decoder."""
    total_samples = sum(n for n, _ in frames)
    stream = bytearray()
    use_flags = flags | (rd.FLAG_HAS_SEEK_TABLE if include_empty_seek else 0)
    stream += make_header(fmt, sr, ch, total_samples, flags=use_flags)
    for ct, pl in extra_chunks_before:
        stream += make_chunk(ct, pl)
    cur = 0
    for n, body in frames:
        stream += pack_audio_frame(cur, n, body)
        cur += n
    seek_off = 0
    if include_empty_seek:
        seek_off = len(stream)
        stream += make_chunk(rd.CHUNK_SEEK_TABLE, struct.pack("<I", 0))
    # Compute exact PCM digest by decoding with verify_md5=False first
    tmp_stream = bytes(stream) + make_footer(total_samples, len(frames), bytes(16), seek_off)
    dec = rd.decode_takx_bytes(tmp_stream, verify_md5=False)
    pcm_md5 = hashlib.md5(dec.pcm_bytes).digest()
    final_stream = bytes(stream) + make_footer(total_samples, len(frames), pcm_md5, seek_off)
    dec2 = rd.decode_takx_bytes(final_stream, verify_md5=True)
    return final_stream, dec2.wav_bytes


# ---------------------------------------------------------------------------
# Residual Encoders for Hand-Crafted Valid Bitstreams
# ---------------------------------------------------------------------------
def enc_res_mode0() -> bytes:
    return b"\x00"


def enc_res_mode1(val: int) -> bytes:
    return struct.pack("<Bq", 1, val)


def enc_res_mode2_rice(vals: Sequence[int], k: int) -> bytes:
    bw = BitWriter()
    for v in vals:
        u = rd.zigzag_encode(v)
        q = u >> k
        rem = u & ((1 << k) - 1)
        for _ in range(q):
            bw.write_bits(0, 1)
        bw.write_bits(1, 1)
        if k > 0:
            bw.write_bits(rem, k)
    return bytes([2, k]) + bw.finish()


def _load_raw_tables() -> Tuple[list, list]:
    doc = json.loads((ROOT / "docs" / "takx_rans_tables.json").read_text(encoding="utf-8"))
    return doc["kParamGgdFreqs"]["values"], doc["kFastGgdFreqs"]["values"]


def _param_sym_encode(q: int) -> Tuple[int, int, int]:
    if q < 32:
        return q, 0, 0
    if q < (1 << 16):
        bw = q.bit_length()
        nb = bw - 2
        tidx = ((nb - 4) << 1) | ((q >> nb) & 1)
        return 32 + tidx, nb, q & ((1 << nb) - 1)
    bw = max(1, q.bit_length())
    return 44, -bw, q


def enc_res_mode4_param(
    vals: Sequence[int],
    shape: int,
    seg_idx: int,
    mod_mode: int,
    seg_scales: Sequence[int],
    parent_res: Optional[Sequence[int]] = None,
    par_gain: int = 64,
) -> bytes:
    param_vals, _ = _load_raw_tables()
    n = len(vals)
    seg_shift = 5 + seg_idx
    seg_len = 1 << seg_shift
    num_segs = (n + seg_len - 1) >> seg_shift
    assert len(seg_scales) == num_segs

    # Precompute freqs/cdfs
    cdfs = []
    for sc in range(16):
        c = 0
        row_c = []
        for f in param_vals[shape][sc]:
            row_c.append(c)
            c += f
        cdfs.append(row_c)

    # Encode trajectory using absolute resets (always exact & simple)
    mbw = BitWriter()
    mbw.write_bits(seg_scales[0], 7)
    for b in range(1, num_segs):
        mbw.write_bits(0, 4)  # 0000 -> absolute 7-bit reset
        mbw.write_bits(seg_scales[b], 7)
    meta = mbw.finish()

    # Forward pass in exact decode order to record (lane, lut_idx, sym) and extra bits
    base_len = n // 4
    rem = n - 4 * base_len
    prev_q = [8, 8, 8, 8]
    ebw = BitWriter()
    ops: List[Tuple[int, int, int]] = []  # (lane, lut_idx, sym)

    def step_fwd(lane: int, idx: int) -> None:
        base_s = seg_scales[idx >> seg_shift]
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
            assert parent_res is not None
            u0 = min(rd.zigzag_encode(parent_res[idx - 1 if idx > 0 else 0]), 1 << 36)
            u1 = min(rd.zigzag_encode(parent_res[idx]), 1 << 36)
            u2 = min(rd.zigzag_encode(parent_res[idx + 1 if idx + 1 < n else n - 1]), 1 << 36)
            env_q4 = (u0 + 2 * u1 + u2) << 2
            scaled_pe = (env_q4 * par_gain + 32) >> 6
            bkb, blut = rd._param_scale_to_kb_lut(base_s)
            ref_q4 = rd.K_PARAM_BASE_MU_Q4[blut] << min(bkb, 30)
            if scaled_pe > 2 * ref_q4:
                delta = 2
            elif scaled_pe > ref_q4 + (ref_q4 >> 1):
                delta = 1
            elif 2 * scaled_pe < ref_q4 and base_s >= 4:
                delta = -1
            else:
                delta = 0
            sc = rd.clamp(base_s + delta, 0, 115)

        kb, lut_idx = rd._param_scale_to_kb_lut(sc)
        u = rd.zigzag_encode(vals[idx])
        q = u >> kb
        lo = u & ((1 << kb) - 1)
        sym, nb, ex = _param_sym_encode(q)
        ops.append((lane, lut_idx, sym))
        if sym == 44:
            bw = -nb
            ebw.write_bits(bw - 1, 6)
            ebw.write_bits(ex, bw)
        elif nb > 0:
            ebw.write_bits(ex, nb)
        if kb > 0:
            ebw.write_bits(lo, kb)
        if mod_mode != 0:
            prev_q[lane] = (prev_q[lane] + min(q, 1024) + 1) >> 1

    for k in range(base_len):
        for lane in range(4):
            step_fwd(lane, lane * base_len + k)
    for rr in range(rem):
        step_fwd(3, 4 * base_len + rr)

    # Reverse pass for 8-bit-renorm rANS
    state = [1 << 23] * 4
    rbytes = bytearray()
    for lane, lut_idx, sym in reversed(ops):
        freq = param_vals[shape][lut_idx][sym]
        cdf = cdfs[lut_idx][sym]
        st = state[lane]
        x_max = ((1 << 23) >> 12) << 8
        x_max *= freq
        while st >= x_max:
            rbytes.append(st & 0xFF)
            st >>= 8
        state[lane] = ((st // freq) << 12) + (st % freq) + cdf
    rbytes.reverse()
    extra = ebw.finish()

    flags = (shape & 3) | ((seg_idx & 3) << 2) | ((mod_mode & 3) << 4)
    out = bytearray([4, flags])
    if mod_mode == 2:
        out.append(par_gain)
    out += struct.pack("<H", len(meta)) + meta
    rb_len = len(rbytes)
    out += bytes((rb_len & 0xFF, (rb_len >> 8) & 0xFF, (rb_len >> 16) & 0xFF))
    for st in state:
        out += struct.pack("<I", st)
    out += rbytes + extra
    return bytes(out)


def enc_res_mode5_fast(vals: Sequence[int], shape: int, seg_idx: int, scale: int) -> bytes:
    _, fast_vals = _load_raw_tables()
    n = len(vals)
    seg_shift = 4 + seg_idx
    seg_len = 1 << seg_shift
    num_segs = (n + seg_len - 1) >> seg_shift

    cdfs = []
    for sc in range(24):
        c = 0
        row_c = []
        for f in fast_vals[shape][sc]:
            row_c.append(c)
            c += f
        cdfs.append(row_c)

    mbw = BitWriter()
    mbw.write_bits(scale, 8)
    for _ in range(1, num_segs):
        mbw.write_bits(1, 1)  # stay
    meta = mbw.finish()

    kb, lut_idx = rd._fast_scale_to_kb_lut(scale)
    ebw = BitWriter()
    ops: List[Tuple[int, int]] = []
    for i, v in enumerate(vals):
        mag = abs(v)
        q = mag >> kb
        lo = mag & ((1 << kb) - 1)
        if q < 16:
            sym = q
            ops.append((i & 3, sym))
        elif q < (1 << 8):
            bw = q.bit_length()
            nb = bw - 2
            tidx = ((nb - 3) << 1) | ((q >> nb) & 1)
            sym = 16 + tidx
            ops.append((i & 3, sym))
            ebw.write_bits(q & ((1 << nb) - 1), nb)
        else:
            bw = max(1, q.bit_length())
            ops.append((i & 3, 24))
            ebw.write_bits(bw - 1, 6)
            ebw.write_bits(q, bw)
        if kb > 0:
            ebw.write_bits(lo, kb)
        if mag != 0:
            ebw.write_bits(1 if v < 0 else 0, 1)

    state = [1 << 16] * 4
    rwords: List[int] = []
    for lane, sym in reversed(ops):
        freq = fast_vals[shape][lut_idx][sym]
        cdf = cdfs[lut_idx][sym]
        st = state[lane]
        x_max = ((1 << 16) >> 11) << 16
        x_max *= freq
        if st >= x_max:
            rwords.append(st & 0xFFFF)
            st >>= 16
        state[lane] = ((st // freq) << 11) + (st % freq) + cdf
    rwords.reverse()
    rbytes = b"".join(struct.pack("<H", w) for w in rwords)
    extra = ebw.finish()

    flags = (shape & 7) | ((seg_idx & 3) << 3)
    out = bytearray([5, flags])
    out += struct.pack("<H", len(meta)) + meta
    nw = len(rwords)
    out += bytes((nw & 0xFF, (nw >> 8) & 0xFF, (nw >> 16) & 0xFF))
    for st in state:
        out += struct.pack("<I", st)
    out += rbytes + extra
    return bytes(out)


def pack_parcor_q(q_codes: Sequence[int], grid_mode: int) -> bytes:
    p = len(q_codes)
    if p == 0:
        return b"\x00"
    bw = BitWriter()
    for g in range(0, p, 4):
        cnt = min(4, p - g)
        small_hdr = rd.parcor_code_limit(g, grid_mode) <= 127
        hdr_bits = 3 if small_hdr else 4
        mx = max(abs(q_codes[g + j]) for j in range(cnt))
        if mx == 0:
            bw.write_bits(0, hdr_bits)
        else:
            w = mx.bit_length() + 1
            bw.write_bits(w - 1, hdr_bits)
            for j in range(cnt):
                bw.write_signed_bits(q_codes[g + j], w)
    buf = bw.finish()
    if len(buf) < 128:
        return bytes([p, len(buf)]) + buf
    return bytes([p, 0x80 | (len(buf) & 0x7F), len(buf) >> 7]) + buf


def pack_edge(parent: int, child: int, delay: int, taps: Sequence[int]) -> bytes:
    out = bytearray(struct.pack("<BBbB", parent, child, delay, len(taps)))
    for t in taps:
        out += struct.pack("<h", t)
    return bytes(out)


def pack_simple_channel(
    res_bytes: bytes,
    *,
    ch_hdr: int = 0,
    nlms_bytes: bytes = b"\x00",
    sf_bytes: bytes = b"\x00\x00",
) -> bytes:
    return bytes([ch_hdr]) + nlms_bytes + sf_bytes + struct.pack("<I", len(res_bytes)) + res_bytes


# ---------------------------------------------------------------------------
# Source Waveform Synthesizers (Encoder-Driven Vectors)
# ---------------------------------------------------------------------------
def synth_int8_mono() -> bytes:
    n = 512
    buf = bytearray()
    for i in range(n):
        if i < 64:
            v = 0
        elif i < 256:
            v = int(round(90.0 * math.sin(2.0 * math.pi * 440.0 * i / 11025.0)))
        else:
            v = ((i * 7) % 180) - 90
        buf.append(max(-128, min(127, v)) + 128)
    return build_wav(11025, 1, 8, bytes(buf))


def synth_int16_stereo(n: int = 2048, hard_clip: bool = False, broadband: bool = False) -> bytes:
    sr = 44100
    buf = bytearray()
    # Deterministic LCG noise when broadband=True so lossy quantization is guaranteed non-zero
    rng = 0x12345678
    for i in range(n):
        t = i / sr
        base = 16000.0 * math.sin(2.0 * math.pi * 440.0 * t) + 6000.0 * math.sin(2.0 * math.pi * 1320.0 * t)
        side = 3500.0 * math.cos(2.0 * math.pi * 220.0 * t)
        if broadband:
            rng = (1664525 * rng + 1013904223) & 0xFFFFFFFF
            n1 = ((rng >> 16) - 32768) * 0.14
            rng = (1664525 * rng + 1013904223) & 0xFFFFFFFF
            n2 = ((rng >> 16) - 32768) * 0.14
            l = max(-32768, min(32767, int(round(base + side + n1))))
            r = max(-32768, min(32767, int(round(base - side + n2))))
        else:
            if hard_clip:
                base *= 2.2
            l = max(-32768, min(32767, int(round(base + side))))
            r = max(-32768, min(32767, int(round(base - side))))
        buf += struct.pack("<hh", l, r)
    return build_wav(sr, 2, 16, bytes(buf))


def synth_int24_stereo() -> bytes:
    sr = 48000
    n = 1024
    buf = bytearray()
    for i in range(n):
        t = i / sr
        l = int(round(5_000_000.0 * math.sin(2.0 * math.pi * 523.25 * t) + 250_000.0 * math.cos(2.0 * math.pi * 2093.0 * t)))
        r = int(round(4_800_000.0 * math.sin(2.0 * math.pi * 523.25 * t + 0.08) - 180_000.0 * math.sin(2.0 * math.pi * 1046.5 * t)))
        for s in (l, r):
            s = max(-8388608, min(8388607, s))
            u = s & 0xFFFFFF
            buf += bytes((u & 0xFF, (u >> 8) & 0xFF, (u >> 16) & 0xFF))
    return build_wav(sr, 2, 24, bytes(buf))


def synth_int32_mono() -> bytes:
    sr = 48000
    n = 512
    buf = bytearray()
    for i in range(n):
        t = i / sr
        v = int(round(1_200_000_000.0 * math.sin(2.0 * math.pi * 330.0 * t) + 123_456_789.0 * math.cos(2.0 * math.pi * 990.0 * t)))
        v = max(-2147483648, min(2147483647, v))
        buf += struct.pack("<i", v)
    return build_wav(sr, 1, 32, bytes(buf))


def synth_float32_special(n: int = 512, broadband: bool = False) -> bytes:
    sr = 48000
    special_l = [
        0x00000000,  # +0.0
        0x80000000,  # -0.0
        0x00000001,  # smallest positive subnormal
        0x80000001,  # smallest negative subnormal
        0x7F800000,  # +Inf
        0xFF800000,  # -Inf
        0x7FC01234,  # quiet NaN with payload
        0x7F805678,  # signaling NaN with payload
        struct.unpack("<I", struct.pack("<f", 2.5))[0],
        struct.unpack("<I", struct.pack("<f", -3.25))[0],
    ]
    buf = bytearray()
    rng = 0xCAFEBABE
    for i in range(n):
        if not broadband and i < len(special_l):
            ul = special_l[i]
            ur = special_l[(len(special_l) - 1) - i]
        else:
            t = i / sr
            fl = 0.55 * math.sin(2.0 * math.pi * 660.0 * t)
            fr = 0.50 * math.sin(2.0 * math.pi * 660.0 * t + 0.15)
            if broadband:
                rng = (1664525 * rng + 1013904223) & 0xFFFFFFFF
                fl += ((rng >> 16) - 32768) / 32768.0 * 0.18
                rng = (1664525 * rng + 1013904223) & 0xFFFFFFFF
                fr += ((rng >> 16) - 32768) / 32768.0 * 0.18
            ul = struct.unpack("<I", struct.pack("<f", fl))[0]
            ur = struct.unpack("<I", struct.pack("<f", fr))[0]
        buf += struct.pack("<II", ul, ur)
    return build_wav(sr, 2, 32, bytes(buf), is_float=True)


def synth_float64_special(n: int = 256, broadband: bool = False) -> bytes:
    sr = 48000
    special = [
        0x0000000000000000,  # +0.0
        0x8000000000000000,  # -0.0
        0x0000000000000001,  # min positive subnormal
        0x8000000000000001,  # min negative subnormal
        0x7FF0000000000000,  # +Inf
        0xFFF0000000000000,  # -Inf
        0x7FF8000012345678,  # quiet NaN payload
        0x7FF0000000000001,  # signaling NaN (App2-E4)
        struct.unpack("<Q", struct.pack("<d", 4.125))[0],
    ]
    buf = bytearray()
    rng = 0xDEADBEEF
    for i in range(n):
        if not broadband and i < len(special):
            u = special[i]
        else:
            t = i / sr
            d = 0.5 * math.sin(2.0 * math.pi * 880.0 * t) + 0.1 * math.cos(2.0 * math.pi * 2640.0 * t)
            if broadband:
                rng = (1664525 * rng + 1013904223) & 0xFFFFFFFF
                d += ((rng >> 16) - 32768) / 32768.0 * 0.15
            u = struct.unpack("<Q", struct.pack("<d", d))[0]
        buf += struct.pack("<Q", u)
    return build_wav(sr, 1, 64, bytes(buf), is_float=True)


def synth_multich_6ch() -> bytes:
    sr = 48000
    n = 1024
    buf = bytearray()
    for i in range(n):
        t = i / sr
        c0 = int(round(14000.0 * math.sin(2.0 * math.pi * 440.0 * t)))
        c1 = int(round(13500.0 * math.sin(2.0 * math.pi * 440.0 * t + 0.05)))
        c2 = int(round((c0 + c1) * 0.45))
        c3 = 0
        c4 = int(round(c0 * 0.6 + 2000.0 * math.cos(2.0 * math.pi * 300.0 * t)))
        c5 = int(round(c1 * 0.6 - 2000.0 * math.cos(2.0 * math.pi * 300.0 * t)))
        buf += struct.pack("<hhhhhh", c0, c1, c2, c3, c4, c5)
    return build_wav(sr, 6, 16, bytes(buf), channel_mask=0x3F)


# ---------------------------------------------------------------------------
# Hand-Crafted Valid Feature Bitstreams (App1-E6, App2-D1, App2-E4)
# ---------------------------------------------------------------------------
def build_handcrafted_valid_vectors() -> List[Tuple[str, bytes, bytes, List[str], bool]]:
    """Returns list of (name, takx_bytes, wav_bytes, features, is_synthetic)."""
    results: List[Tuple[str, bytes, bytes, List[str], bool]] = []

    # 1. Residual Modes 0, 1, 2 + common_wb + extra_wb + frame_diff=2
    n = 64
    f_hdr = bytes([(2 << 5) | 2, 0, 0])  # frame_diff=2, common_wb=2, decorr=0, post_fir=0
    # ch0: Mode 0 (AllZero), extra_wb=1
    ch0 = pack_simple_channel(enc_res_mode0(), ch_hdr=(1 << 1))
    # ch1: Mode 1 (Constant=1), extra_wb=0 (keep small so 2nd-order prefix sum stays within Int16!)
    ch1 = pack_simple_channel(enc_res_mode1(1), ch_hdr=0)
    # ch2: Mode 2 (GolombRice k=2), extra_wb=1, small oscillating residuals
    rice_vals = [((i % 5) - 2) if (i % 4 == 0) else 0 for i in range(n)]
    ch2 = pack_simple_channel(enc_res_mode2_rice(rice_vals, 2), ch_hdr=(1 << 1))
    tx, wav = wrap_takx_frames(rd.FMT_INT16, 44100, 3, [(n, f_hdr + ch0 + ch1 + ch2)])
    results.append((
        "feat_modes_012_wb_fdiff2",
        tx,
        wav,
        ["res_mode_0", "res_mode_1", "res_mode_2", "common_wb", "extra_wb", "frame_diff_2"],
        False,
    ))

    # 2. Synthetic TAK-X v2 Mode 4 (ParametricGgdRans): mod_mode 0, 1, 2 AND row (shape=3, lut_idx=15)
    n4 = 128
    p_vals = [((i * 19 + 5) % 61) - 30 for i in range(n4)]
    c_vals = [((i * 23 + 11) % 51) - 25 for i in range(n4)]
    # Frame 0 (stereo decorr=1 L-S -> ch0 parent, ch1 child): ch0 uses mod_mode=0 shape=3 scale=15 (row 3,15!),
    # ch1 uses mod_mode=2 (cross-channel parent modulation)
    m4_ch0 = enc_res_mode4_param(p_vals, shape=3, seg_idx=0, mod_mode=0, seg_scales=[15, 15, 15, 15])
    m4_ch1 = enc_res_mode4_param(c_vals, shape=1, seg_idx=1, mod_mode=2, seg_scales=[6, 8], parent_res=p_vals, par_gain=80)
    f4_0 = bytes([0, 1, 0]) + pack_simple_channel(m4_ch0) + pack_simple_channel(m4_ch1)
    # Frame 1: mod_mode=1 (per-lane adaptive)
    m4_ch0_b = enc_res_mode4_param(p_vals, shape=2, seg_idx=0, mod_mode=1, seg_scales=[5, 7, 9, 11])
    m4_ch1_b = enc_res_mode4_param(c_vals, shape=0, seg_idx=0, mod_mode=1, seg_scales=[4, 6, 8, 10])
    f4_1 = bytes([0, 0, 0]) + pack_simple_channel(m4_ch0_b) + pack_simple_channel(m4_ch1_b)
    tx, wav = wrap_takx_frames(rd.FMT_INT16, 44100, 2, [(n4, f4_0), (n4, f4_1)])
    results.append((
        "synthetic_v2_mode4_mod012_row3_15",
        tx,
        wav,
        ["res_mode_4", "mode4_mod_0", "mode4_mod_1", "mode4_mod_2", "mode4_row_3_15", "decorr_1"],
        True,
    ))

    # 3. Mode 5 (FastRans16) shapes 0 and 3
    n5 = 128
    vals5 = [((i * 31 + 7) % 81) - 40 for i in range(n5)]
    f5_body = (
        bytes([0, 0, 0])
        + pack_simple_channel(enc_res_mode5_fast(vals5, shape=0, seg_idx=1, scale=10))
        + pack_simple_channel(enc_res_mode5_fast(vals5, shape=3, seg_idx=2, scale=18))
    )
    tx, wav = wrap_takx_frames(rd.FMT_INT16, 44100, 2, [(n5, f5_body)])
    results.append((
        "feat_mode5_shapes_0_3",
        tx,
        wav,
        ["res_mode_5", "mode5_shape_0", "mode5_shape_3"],
        False,
    ))

    # 4. Decorrelation modes 1 (L-S), 5 (M-S+FIR), 6 (3-step lifting), 7 (sub-block M-S+FIR) + post-LPC FIR
    nd = 64
    r_a = [((i * 13 + 3) % 41) - 20 for i in range(nd)]
    r_b = [((i * 17 + 9) % 37) - 18 for i in range(nd)]
    ch_a = pack_simple_channel(enc_res_mode2_rice(r_a, 3))
    ch_b = pack_simple_channel(enc_res_mode2_rice(r_b, 3))
    # Frame 0: decorr=1 (L-S) + post_fir_flag=1 (0->1, delay=1, 3 taps)
    d1 = bytes([0, 1, 1]) + pack_edge(0, 1, 1, [512, 2048, -256]) + ch_a + ch_b
    # Frame 1: decorr=5 (M-S + 1 FIR edge 0->1, 5 taps)
    d5 = bytes([0, 5, 1]) + pack_edge(0, 1, 0, [256, -512, 3072, 512, -128]) + bytes([0]) + ch_a + ch_b
    # Frame 2: decorr=6 (3-step lifting: P1 3t, U2 1t, P3 0t direct)
    d6 = (
        bytes([0, 6, 3])
        + pack_edge(1, 0, 0, [512, 2048, 512])
        + pack_edge(0, 1, 0, [1024])
        + pack_edge(0, 1, 0, [])
        + bytes([0])
        + ch_a
        + ch_b
    )
    # Frame 3: decorr=7 (sub-block M-S + FIR, B=2, block 0 has 3 taps, block 1 has 0 taps)
    d7 = (
        bytes([0, 7, 2])
        + pack_edge(0, 1, -1, [256, 1536, 256])
        + pack_edge(0, 1, 0, [])
        + bytes([0])
        + ch_a
        + ch_b
    )
    tx, wav = wrap_takx_frames(rd.FMT_INT16, 44100, 2, [(nd, d1), (nd, d5), (nd, d6), (nd, d7)])
    results.append((
        "feat_decorr_1_5_6_7_postfir",
        tx,
        wav,
        ["decorr_1", "decorr_5", "decorr_6", "decorr_7", "post_fir"],
        False,
    ))

    # 5. Sparse LPC, dshift, PARCOR grid 3, RangeClamp ctype=1 (i16) & ctype=2 (i32)
    ns = 64
    r_s = [((i * 11 + 2) % 21) - 10 for i in range(ns)]
    res_s = enc_res_mode2_rice(r_s, 2)
    # ch0: extended NLMS (0 stages, has_clamp=1, ctype=1 i16 [-12000, 12000]), sf_flags: grid=3 | has_dsh(0x04) | has_sparse(0x10)
    nlms_c1 = bytes([0x88, 0x01]) + struct.pack("<hh", -12000, 12000)
    sf_c1 = (
        bytes([3 | 0x04 | 0x10, 2])  # grid=3, dshift=2, has_sparse
        + pack_parcor_q([-120, 40, -10, 5], 3)
        + bytes([2])  # k_sparse=2
        + struct.pack("<HhHh", 8, 256, 17, -128)
    )
    ch_s0 = pack_simple_channel(res_s, nlms_bytes=nlms_c1, sf_bytes=sf_c1)
    # ch1: extended NLMS (0 stages, has_clamp=1, ctype=2 i32 [-20000, 20000])
    nlms_c2 = bytes([0x88, 0x02]) + struct.pack("<ii", -20000, 20000)
    sf_c2 = bytes([3]) + pack_parcor_q([-80, 20], 3)
    ch_s1 = pack_simple_channel(res_s, nlms_bytes=nlms_c2, sf_bytes=sf_c2)
    tx, wav = wrap_takx_frames(rd.FMT_INT16, 44100, 2, [(ns, bytes([0, 0, 0]) + ch_s0 + ch_s1)])
    results.append((
        "feat_sparse_dshift_grid3_clamp12",
        tx,
        wav,
        ["sparse_lpc", "dshift", "parcor_grid_3", "range_clamp_1", "range_clamp_2"],
        False,
    ))

    # 6. Legacy v2 64-tap NLMS modes 1, 2, 3 (with saturated +/-16383 regressors pinning exact 64-bit E!)
    # Use Int32 stream so large saturated residuals (+/- 200000 with nlms_shift=1 -> +/-16383 regressors!)
    # stay comfortably within Int32 while pushing sum(x^2) > 2^32 after 32 samples (App1-B2).
    nn = 96
    sat_res = [(40000 if (i % 2 == 0) else -40000) for i in range(nn)]
    sat_res_b = enc_res_mode2_rice(sat_res, 15)
    # Frame 0 (2 ch, decorr=1 L-S so ch0 is parent of ch1): ch0 nlms_mode=1 shift=1, ch1 nlms_mode=3 shift=1 (cross!)
    nlms_f0 = (
        bytes([0, 1, 0])
        + pack_simple_channel(sat_res_b, nlms_bytes=bytes([(1 << 2) | 1]))
        + pack_simple_channel(sat_res_b, nlms_bytes=bytes([(1 << 2) | 3]))
    )
    # Frame 1: ch0 nlms_mode=2 shift=1, ch1 nlms_mode=0
    nlms_f1 = (
        bytes([0, 0, 0])
        + pack_simple_channel(sat_res_b, nlms_bytes=bytes([(1 << 2) | 2]))
        + pack_simple_channel(enc_res_mode0(), nlms_bytes=bytes([0]))
    )
    tx, wav = wrap_takx_frames(rd.FMT_INT32, 48000, 2, [(nn, nlms_f0), (nn, nlms_f1)])
    results.append((
        "synthetic_v2_legacy_nlms_123_sat64",
        tx,
        wav,
        ["legacy_nlms_1", "legacy_nlms_2", "legacy_nlms_3"],
        True,
    ))

    # 7. Huber-NLMS block size B=4 (tap_code=1, batch_code=0), leak=true, and cross-channel stages (tap_code=6 & 7)
    nh = 96
    rh0 = [((i * 29 + 7) % 101) - 50 for i in range(nh)]
    rh1 = [((i * 37 + 3) % 91) - 45 for i in range(nh)]
    # ch0: 1 temporal Huber stage: tap_code=1 (32t), mu_code=3, batch_code=0 (B=4!), leak=1 (0x80)
    st_b4_leak = struct.pack("<BbB", 1 | (3 << 3) | (0 << 6) | 0x80, 0, 4 | (2 << 4))
    # ch1 (child of ch0 via decorr=1): 2 stages: cross32 B=4 (tap_code=6, batch=0) + cross64 B=8 leak (tap_code=7, batch=1, leak=1)
    st_cross32 = struct.pack("<BbB", 6 | (3 << 3) | (0 << 6), 0, 3 | (2 << 4))
    st_cross64 = struct.pack("<BbB", 7 | (2 << 3) | (1 << 6) | 0x80, 0, 0 | (1 << 4))
    h_body = (
        bytes([0, 1, 0])
        + pack_simple_channel(enc_res_mode2_rice(rh0, 4), nlms_bytes=bytes([0x81]) + st_b4_leak)
        + pack_simple_channel(enc_res_mode2_rice(rh1, 4), nlms_bytes=bytes([0x82]) + st_cross32 + st_cross64)
    )
    tx, wav = wrap_takx_frames(rd.FMT_INT16, 44100, 2, [(nh, h_body)])
    results.append((
        "feat_huber_b4_cross_leak",
        tx,
        wav,
        ["huber_b4", "huber_leak", "huber_cross_32", "huber_cross_64"],
        False,
    ))

    # 8. Float32 mode 0x00 (all +0.0) + mode 0x02 with mant_tz=24 (exact integer-scaled)
    nf = 32
    f32_zero_body = b"\x00"
    q_int_body = bytes([0, 0, 0]) + pack_simple_channel(enc_res_mode2_rice([i - 16 for i in range(nf)], 3))
    f32_exact_body = struct.pack("<BbI", 0x02, 8, len(q_int_body)) + q_int_body + bytes([24])
    tx, wav = wrap_takx_frames(rd.FMT_FLOAT32, 48000, 1, [(nf, f32_zero_body), (nf, f32_exact_body)])
    results.append((
        "feat_float32_zero_and_mant24",
        tx,
        wav,
        ["float32_mode_00", "float32_mant_tz_24"],
        False,
    ))

    # 9. Float64 mode 0x00 (all +0.0) + mode 0x01 with mant_tz=53 (exact integer-scaled)
    f64_zero_body = b"\x00"
    f64_exact_body = struct.pack("<BbI", 0x01, 10, len(q_int_body)) + q_int_body + bytes([53])
    tx, wav = wrap_takx_frames(rd.FMT_FLOAT64, 48000, 1, [(nf, f64_zero_body), (nf, f64_exact_body)])
    results.append((
        "feat_float64_zero_and_mant53",
        tx,
        wav,
        ["float64_mode_00", "float64_mant_tz_53"],
        False,
    ))

    # 10. Zero-sample stream + empty SeekTable (count=0) + TagMeta chunk
    tag_payload = bytearray(struct.pack("<I", 2))
    for k, v in ((b"ARTIST", b"TAKX Conformance"), (b"TITLE", b"Zero Sample Empty Seek")):
        tag_payload += struct.pack("<II", len(k), len(v)) + k + v
    tx, wav = wrap_takx_frames(
        rd.FMT_INT16,
        44100,
        2,
        [],
        extra_chunks_before=[(rd.CHUNK_TAGS, bytes(tag_payload))],
        include_empty_seek=True,
        flags=rd.FLAG_HAS_MD5 | rd.FLAG_HAS_TAGS,
    )
    results.append((
        "feat_zero_samples_empty_seek_tags",
        tx,
        wav,
        ["zero_samples", "empty_seek_table", "tag_meta"],
        False,
    ))

    return results


# ---------------------------------------------------------------------------
# Invalid Conformance Vector Builder (ALL 96 Rules R8.1-R8.96!)
# ---------------------------------------------------------------------------
def build_all_96_invalid_vectors(
    base_takx: bytes,
    seek_takx: bytes,
    hybrid_takx: bytes,
    hybrid_corr: bytes,
    hybrid_corr_other: bytes,
    hybrid_f32_takx: bytes,
    hybrid_f32_corr: bytes,
    f32_takx: bytes,
    f64_takx: bytes,
) -> List[Dict[str, object]]:
    """Build 96 invalid vectors (one per rule R8.1-R8.96) with CRCs repaired so the exact rule fires."""
    cases: List[Dict[str, object]] = []

    def add(
        rule: str,
        slug: str,
        takx_bytes: bytes,
        reason: str,
        *,
        corr_bytes: Optional[bytes] = None,
        seek: Optional[str] = None,
        shared_takx_ref: Optional[str] = None,
    ) -> None:
        cases.append({
            "rule": rule,
            "name": f"{rule.lower().replace('.', '_')}_{slug}",
            "takx_bytes": takx_bytes,
            "corr_bytes": corr_bytes,
            "seek": seek,
            "shared_takx_ref": shared_takx_ref,
            "reason": reason,
        })

    def fix_hdr_crc(b: bytearray) -> bytes:
        struct.pack_into("<I", b, 30, crc32_ieee(bytes(b[:30])))
        return bytes(b)

    def fix_corr_hdr_crc(b: bytearray) -> bytes:
        struct.pack_into("<I", b, 58, crc32_ieee(bytes(b[:58])))
        return bytes(b)

    def fix_corr_ftr_crc(b: bytearray, foff: int) -> bytes:
        struct.pack_into("<I", b, foff + 57, crc32_ieee(bytes(b[foff : foff + 57])))
        return bytes(b)

    def make_single_frame_stream(
        fmt: int,
        ch: int,
        n_samples: int,
        body: bytes,
        *,
        flags: int = 0,
    ) -> bytes:
        s = bytearray(make_header(fmt, 44100, ch, n_samples, flags=flags))
        s += pack_audio_frame(0, n_samples, body)
        s += make_footer(n_samples, 1, bytes(16))
        return bytes(s)

    def make_int_rule_stream(ch: int, n_samples: int, body: bytes) -> bytes:
        return make_single_frame_stream(rd.FMT_INT16, ch, n_samples, body, flags=0)

    def make_res_rule_stream(res_bytes: bytes, n_samples: int = 64, ch: int = 1, decorr: int = 0) -> bytes:
        body = bytearray([0, decorr, 0])
        if ch == 2:
            body += pack_simple_channel(enc_res_mode0())
        body += pack_simple_channel(res_bytes)
        return make_int_rule_stream(ch, n_samples, bytes(body))

    # --- 8.1 Stream Header (R8.1-R8.10) ---
    add("R8.1", "truncated_header", base_takx[:16], "Truncated stream header (< 34 bytes)")

    b = bytearray(base_takx)
    b[0:4] = b"TKX1"
    add("R8.2", "bad_magic_tkx1", fix_hdr_crc(b), "Invalid stream magic (TKX1 instead of TKX2)")

    b = bytearray(base_takx)
    b[30] ^= 0x01
    add("R8.3", "bad_header_crc", bytes(b), "Header CRC-32 mismatch")

    b = bytearray(base_takx)
    b[4] = 3
    add("R8.4", "bad_version", fix_hdr_crc(b), "Unsupported container version (3 != 2)")

    b = bytearray(base_takx)
    b[5] |= 0x40
    add("R8.5", "reserved_header_flag", fix_hdr_crc(b), "Reserved header flag bit 6 set with valid CRC")

    b = bytearray(base_takx)
    b[6] = 6
    add("R8.6", "unknown_sample_format", fix_hdr_crc(b), "SampleFormat > 5 with valid CRC")

    b = bytearray(base_takx)
    b[7] = 24
    add("R8.7", "bps_mismatch", fix_hdr_crc(b), "BitsPerSample mismatch with SampleFormat")

    b = bytearray(base_takx)
    struct.pack_into("<H", b, 12, 33)
    add("R8.8", "channels_out_of_range", fix_hdr_crc(b), "Channels=33 outside 1..32")

    b = bytearray(base_takx)
    struct.pack_into("<I", b, 8, 768001)
    add("R8.9", "samplerate_out_of_range", fix_hdr_crc(b), "SampleRate=768001 outside 1..768000")

    b = bytearray(base_takx)
    b[5] |= rd.FLAG_LOSSY
    b[26] = 6
    add("R8.10", "lossy_quality_out_of_range", fix_hdr_crc(b), "LossyQuality=6 with Lossy flag set")

    # --- 8.2 Container, Metadata & Footer (R8.11-R8.26) ---
    add("R8.11", "truncated_chunk_body", base_takx[:60], "Stream truncated inside chunk body")

    s = bytearray(make_header(rd.FMT_INT16, 44100, 1, 0, flags=0))
    s += struct.pack("<BQ", rd.CHUNK_TAGS, (64 * 1024 * 1024) + 1)
    add("R8.12", "oversized_chunk_cap", bytes(s), "TagMeta chunk length exceeds 64 MiB safety cap")

    b = bytearray(base_takx)
    b[len(b) // 2] ^= 0x40
    add("R8.13", "bad_chunk_crc", bytes(b), "Bit flip inside chunk payload breaking CRC-32")

    s = bytearray(make_header(rd.FMT_INT16, 44100, 1, 0, flags=0))
    s += make_chunk(rd.CHUNK_CORR_FRAME, b"\x00" * 16)  # 0x11 rejected in .takx
    s += make_footer(0, 0, bytes(16))
    add("R8.14", "unknown_chunk_type_0x11", bytes(s), "CorrFrame (0x11) chunk inside .takx stream")

    # R8.15: WaveMeta 64-bit wrap (head_len=4096, tail_len=2^64-4096 with ExactFile set!)
    s = bytearray(make_header(rd.FMT_INT16, 44100, 1, 0, flags=rd.FLAG_HAS_WAVE_META | rd.FLAG_EXACT_FILE))
    s += make_chunk(rd.CHUNK_WAVE_META, struct.pack("<QQ", 4096, (1 << 64) - 4096))
    s += make_footer(0, 0, bytes(16))
    add("R8.15", "wavemeta_64bit_wrap", bytes(s), "WaveMeta head_len+tail_len 64-bit wrap")

    s = bytearray(make_header(rd.FMT_INT16, 44100, 1, 0, flags=rd.FLAG_HAS_TAGS))
    s += make_chunk(rd.CHUNK_TAGS, struct.pack("<III", 1, 0, 0))  # key_len == 0
    s += make_footer(0, 0, bytes(16))
    add("R8.16", "tagmeta_zero_key_len", bytes(s), "TagMeta entry with key_len=0")

    s = bytearray(make_header(rd.FMT_INT16, 44100, 1, 0, flags=rd.FLAG_HAS_SEEK_TABLE))
    s += make_chunk(rd.CHUNK_SEEK_TABLE, struct.pack("<I", 0) + b"\x00")  # count=0 len=5
    s += make_footer(0, 0, bytes(16))
    add("R8.17", "seektable_bad_len", bytes(s), "Empty SeekTable with trailing byte (len=5)")

    s = bytearray(make_header(rd.FMT_INT16, 44100, 1, 0, flags=0))
    s += make_chunk(rd.CHUNK_AUDIO_FRAME, b"\x00" * 5)
    s += make_footer(0, 0, bytes(16))
    add("R8.18", "audio_frame_too_small", bytes(s), "AudioFrame payload shorter than 12 bytes")

    s = bytearray(make_header(rd.FMT_INT16, 44100, 1, 65537, flags=0))
    s += make_chunk(rd.CHUNK_AUDIO_FRAME, struct.pack("<QI", 0, 65537) + b"\x00\x00\x00\x01")
    s += make_footer(65537, 1, bytes(16))
    add("R8.19", "audio_frame_nsamples_65537", bytes(s), "AudioFrame n_samples=65537 > 65536")

    b = bytearray(base_takx)
    off = 34
    while off < len(b) and b[off] != 0xFF:
        ct = b[off]
        pl = struct.unpack_from("<Q", b, off + 1)[0]
        if ct == 0x10:
            struct.pack_into("<Q", b, off + 9, 17)
            struct.pack_into("<I", b, off + 9 + pl, crc32_ieee(bytes(b[off : off + 9 + pl])))
            break
        off += 9 + pl + 4
    add("R8.20", "non_contiguous_frame", bytes(b), "AudioFrame start_sample != expected_next_sample")

    add("R8.21", "truncated_footer", base_takx[:-12], "Stream truncated inside 49-byte StreamFooter")

    b = bytearray(base_takx)
    foff = len(b) - 49
    b[foff + 45 : foff + 49] = b"BADM"
    struct.pack_into("<I", b, foff + 41, crc32_ieee(bytes(b[foff : foff + 41])))
    add("R8.22", "bad_footer_magic", bytes(b), "Footer magic != 2XKT with valid CRC")

    b = bytearray(base_takx)
    b[-6] ^= 0xFF
    add("R8.23", "bad_footer_crc", bytes(b), "Footer CRC-32 mismatch")

    b = bytearray(base_takx)
    foff = len(b) - 49
    ts = struct.unpack_from("<Q", b, foff + 1)[0]
    struct.pack_into("<Q", b, foff + 1, ts + 1)
    struct.pack_into("<I", b, foff + 41, crc32_ieee(bytes(b[foff : foff + 41])))
    add("R8.24", "footer_total_samples_mismatch", bytes(b), "Footer TotalSamples off by 1 with valid CRC")

    b = bytearray(base_takx)
    foff = len(b) - 49
    tf = struct.unpack_from("<Q", b, foff + 9)[0]
    struct.pack_into("<Q", b, foff + 9, tf + 1)
    struct.pack_into("<I", b, foff + 41, crc32_ieee(bytes(b[foff : foff + 41])))
    add("R8.25", "footer_total_frames_mismatch", bytes(b), "Footer TotalFrames off by 1 with valid CRC")

    # R8.26: Stale PCM MD5 with valid header, chunk, and footer CRCs (App2-A1!)
    b = bytearray(base_takx)
    foff = len(b) - 49
    b[foff + 25] ^= 0xFF
    struct.pack_into("<I", b, foff + 41, crc32_ieee(bytes(b[foff : foff + 41])))
    add("R8.26", "bad_pcm_md5", bytes(b), "Stale footer PCM MD5 with repaired footer CRC")

    # --- 8.3 Random-Access Seek (R8.27-R8.32) ---
    add("R8.27", "seek_end_before_start", seek_takx, "Seek range end < start", seek="5000:1000")
    s_trunc_seek = make_header(rd.FMT_INT16, 44100, 1, 100, flags=0) + bytes(26)
    add("R8.28", "seek_truncated_footer", s_trunc_seek, "Seekable file shorter than header + footer (< 83 bytes)", seek="0:100")

    # R8.29: Unknown chunk inserted inside seek stream before frames
    s = bytearray(make_header(rd.FMT_INT16, 44100, 1, 64, flags=0))
    s += make_chunk(0x42, b"\x01\x02")
    s += pack_audio_frame(0, 64, b"\x00\x00\x00\x01")
    s += make_footer(64, 1, bytes(16))
    add("R8.29", "seek_unknown_chunk", bytes(s), "Unknown chunk type encountered during --seek", seek="0:32")

    # R8.30: SeekTable entry 0 rewritten to point to frame 1 (f_start > range_start)
    # Build 2-frame stream where SeekTable entry 0 points to frame 1's offset!
    s = bytearray(make_header(rd.FMT_INT16, 44100, 1, 128, flags=rd.FLAG_HAS_SEEK_TABLE))
    f0_off = len(s)
    s += pack_audio_frame(0, 64, b"\x00\x00\x00\x01")
    f1_off = len(s)
    s += pack_audio_frame(64, 64, b"\x00\x00\x00\x01")
    st_off = len(s)
    # Point base_offset at f1_off so entry 0 claims start=0 is at f1_off!
    st_pl = struct.pack("<IQ", 2, f1_off) + struct.pack("<IH", 0, 63) + struct.pack("<IH", 0, 63)
    s += make_chunk(rd.CHUNK_SEEK_TABLE, st_pl)
    s += make_footer(128, 2, bytes(16), st_off)
    add("R8.30", "seek_missed_start_sample", bytes(s), "SeekTable points past range_start (f_start > range_start)", seek="0:32")

    # R8.31: Non-contiguous second frame during seek
    s = bytearray(make_header(rd.FMT_INT16, 44100, 1, 128, flags=0))
    s += pack_audio_frame(0, 64, b"\x00\x00\x00\x01")
    s += pack_audio_frame(70, 64, b"\x00\x00\x00\x01")
    s += make_footer(128, 2, bytes(16))
    add("R8.31", "seek_non_contiguous", bytes(s), "Non-contiguous frame index during --seek", seek="32:96")

    # R8.32: Footer claims 128 samples, but stream only contains 64 samples
    s = bytearray(make_header(rd.FMT_INT16, 44100, 1, 128, flags=0))
    s += pack_audio_frame(0, 64, b"\x00\x00\x00\x01")
    s += make_footer(128, 1, bytes(16))
    add("R8.32", "seek_short_stream", bytes(s), "Stream ends before want_samples during --seek", seek="32:128")

    # --- 8.4 Integer Frame Header, Decorrelation, and Predictors (R8.33-R8.66) ---
    add("R8.33", "int_truncated_hdr", make_int_rule_stream(1, 16, b"\x00\x00"), "Truncated integer frame header (< 3 bytes)")
    add("R8.34", "int_hdr0_reserved", make_int_rule_stream(1, 16, b"\x80\x00\x00\x01"), "hdr0 reserved bit 7 set")
    add("R8.35", "int_frame_diff_3", make_int_rule_stream(1, 16, b"\x60\x00\x00\x01"), "frame_diff == 3")
    add("R8.36", "int_decorr_type_8", make_int_rule_stream(2, 16, b"\x00\x08\x00\x01\x01"), "decorr_type == 8")
    add("R8.37", "int_stereo_decorr_mono", make_int_rule_stream(1, 16, b"\x00\x03\x00\x01"), "Stereo decorr_type=3 on mono stream")
    add("R8.38", "int_truncated_edge", make_int_rule_stream(2, 16, b"\x00\x04\x01\x00\x01"), "Truncated DecorrEdge record")
    add("R8.39", "int_edge_self_loop", make_int_rule_stream(2, 16, b"\x00\x04\x01\x00\x00\x00\x00\x00"), "DecorrEdge parent == child")
    add("R8.40", "int_edge_delay_13", make_int_rule_stream(2, 16, b"\x00\x04\x01\x00\x01\x0d\x00\x00"), "DecorrEdge delay=13 > 12")
    add("R8.41", "int_edge_bad_ntaps", make_int_rule_stream(2, 16, b"\x00\x04\x01\x00\x01\x00\x02\x00"), "DecorrEdge n_taps=2 invalid")
    add("R8.42", "int_mode6_bad_nedges", make_int_rule_stream(2, 16, b"\x00\x06\x02\x00"), "Mode 6 n_edges=2 != 3")
    add("R8.43", "int_mode7_bad_dir", make_int_rule_stream(2, 16, b"\x00\x07\x02\x01\x00\x00\x00\x00\x01\x00\x00\x00"), "Mode 7 edge parent!=0")
    add("R8.44", "int_forest_cycle", make_int_rule_stream(3, 16, b"\x00\x04\x02\x00\x01\x00\x00\x01\x00\x00\x00\x00"), "Mode 4 cyclic forest edges")
    add("R8.45", "int_post_fir_flag_2", make_int_rule_stream(1, 16, b"\x00\x00\x02"), "post_fir_flag == 2")
    add("R8.46", "int_truncated_ch_hdr", make_int_rule_stream(1, 16, b"\x00\x00\x00"), "Truncated channel header")
    add("R8.47", "int_nlms_shift_25", make_int_rule_stream(1, 16, b"\x00\x00\x00\x00\x64"), "Legacy nlms_shift=25 > 24")
    add("R8.48", "int_ext_nlms_reserved", make_int_rule_stream(1, 16, b"\x00\x00\x00\x00\x90"), "Extended nlms_hdr reserved bit set")
    add("R8.49", "int_huber_5_stages", make_int_rule_stream(1, 16, b"\x00\x00\x00\x00\x85"), "Huber n_stages=5 > 4")
    add("R8.50", "int_huber_shift_25", make_int_rule_stream(1, 16, b"\x00\x00\x00\x00\x81\x00\x19\x00"), "Huber shift_s=25 > 24")
    add("R8.51", "int_range_clamp_ctype3", make_int_rule_stream(1, 16, b"\x00\x00\x00\x00\x88\x03"), "RangeClamp ctype=3 invalid")
    add("R8.52", "int_nsf_1", make_int_rule_stream(1, 16, b"\x00\x00\x00\x80\x00\x01"), "Multi-subframe n_sf=1 < 2")
    add("R8.53", "int_sf_len_zero", make_int_rule_stream(1, 16, b"\x00\x00\x00\x80\x00\x02\x00\x00"), "Subframe length sl=0")
    add("R8.54", "int_sf_flags_reserved", make_int_rule_stream(1, 16, b"\x00\x00\x00\x00\x00\x80"), "sf_flags bit 7 set")
    add("R8.55", "int_dshift_13", make_int_rule_stream(1, 16, b"\x00\x00\x00\x00\x00\x04\x0d"), "dshift=13 > 12")
    add("R8.56", "int_lpc_order_253", make_int_rule_stream(1, 300, b"\x00\x00\x00\x00\x00\x00\xfd"), "LPC order P=253 > 252")
    add("R8.57", "int_lpc_nbytes_1025", make_int_rule_stream(1, 16, b"\x00\x00\x00\x00\x00\x00\x04\x81\x08" + b"\x00" * 1025), "PARCOR nbytes=1025 > 1024")

    bw = BitWriter()
    bw.write_bits(20, 5)
    d_bad = bw.finish()
    add("R8.58", "int_direct_lpc_code20", make_int_rule_stream(1, 16, bytes([0, 0, 0, 0, 0, 0x40, 1, len(d_bad)]) + d_bad), "Direct LPC group code=20 > 19")

    bw = BitWriter()
    bw.write_bits(10, 4)
    bw.write_signed_bits(600, 11)
    p_bad = bw.finish()
    add("R8.59", "int_parcor_code_exceeds_grid", make_int_rule_stream(1, 16, bytes([0, 0, 0, 0, 0, 0, 1, len(p_bad)]) + p_bad), "PARCOR code 600 > grid 0 limit 511")

    # R8.60: Levinson overflow > 2^48 (64 codes of +2047/+1365 in grid 2)
    q_ovf = [2047] * 32 + [1365] * 32
    p_ovf = pack_parcor_q(q_ovf, 2)
    add("R8.60", "int_levinson_overflow", make_int_rule_stream(1, 128, bytes([0, 0, 0, 0, 0, 2]) + p_ovf + struct.pack("<I", 1) + b"\x00"), "Levinson expansion intermediate > 2^48")

    add("R8.61", "int_ltp_lag_31", make_int_rule_stream(1, 64, bytes([0, 0, 0, 0, 0, 0x08, 0]) + struct.pack("<Hhhh", 31, 0, 0, 0)), "LTP pitch_lag=31 < 32")
    add("R8.62", "int_sparse_count_9", make_int_rule_stream(1, 64, b"\x00\x00\x00\x00\x00\x10\x00\x09"), "Sparse LPC k_sparse=9 > 8")
    add("R8.63", "int_res_len_wrap", make_int_rule_stream(1, 16, b"\x00\x00\x00\x00\x00\x00\x00\xff\xff\xff\xff"), "Channel res_len=0xFFFFFFFF > remaining")
    add("R8.64", "int_cross_nlms_no_parent", make_int_rule_stream(1, 16, b"\x00\x00\x00\x00\x03\x00\x00\x01\x00\x00\x00\x00"), "Legacy cross-channel NLMS mode 3 on mono")

    # R8.65: INT64_MIN residual (Mode 1 Constant 0x8000000000000000)
    add("R8.65", "int_residual_int64_min", make_res_rule_stream(struct.pack("<BQ", 1, 1 << 63), 16), "INT64_MIN residual exceeds 2^42 safety limit")

    # R8.66: Valid residual within 2^42 (e.g., 40000) exceeding Int16 [-32768, 32767]
    add("R8.66", "int16_sample_out_of_range", make_res_rule_stream(enc_res_mode1(40000), 16), "Reconstructed sample 40000 exceeds Int16 range")

    # --- 8.5 Residual Entropy Coding (R8.67-R8.76) ---
    add("R8.67", "res_unknown_mode_6", make_res_rule_stream(b"\x06\x00", 16), "Unknown residual mode 6")
    add("R8.68", "res_mode1_truncated", make_res_rule_stream(b"\x01\x02\x03", 16), "Truncated Mode 1 Constant payload")

    # R8.69: Golomb-Rice q == 4097 (4097 zero bits + 1 bit) AND k == 32 > 31 (App2-E1)
    rice_4097 = bytes([2, 0]) + bytes(512) + bytes([0x02])
    add("R8.69", "res_rice_q_4097", make_res_rule_stream(rice_4097, 1), "Golomb-Rice unary quotient q=4097 > 4096")
    add("R8.69", "res_rice_k_32", make_res_rule_stream(bytes([2, 32, 0, 0]), 16), "Golomb-Rice parameter k=32 > 31")

    # R8.70: Mode 3 freq sum == 2047
    m3_bad_sum = bytes([3, 0, 1, 0x80 | (2046 & 0x7F), 2046 >> 7]) + bytes(24)
    add("R8.70", "res_mode3_freq_sum_2047", make_res_rule_stream(m3_bad_sum, 16), "Mode 3 frequency sum 2047 != 2048")

    # R8.71: Mode 5 initial state 65535 < 65536
    m5_ok = bytearray(enc_res_mode5_fast([0] * 16, 0, 0, 0))
    mlen5 = struct.unpack_from("<H", m5_ok, 2)[0]
    struct.pack_into("<I", m5_ok, 4 + mlen5 + 3, 65535)
    add("R8.71", "res_mode5_init_state_65535", make_res_rule_stream(bytes(m5_ok), 16), "Mode 5 initial rANS state 65535 < 65536")

    # R8.72: Mode 4 reserved flag bit 6 set
    m4_ok = bytearray(enc_res_mode4_param([0] * 32, 0, 0, 0, [0]))
    m4_ok[1] |= 0x40
    add("R8.72", "res_mode4_reserved_flags", make_res_rule_stream(bytes(m4_ok), 32), "Mode 4 reserved flag bit set")

    # R8.73: Mode 5 reserved flag bit 7 set
    m5_res = bytearray(enc_res_mode5_fast([0] * 16, 0, 0, 0))
    m5_res[1] |= 0x80
    add("R8.73", "res_mode5_reserved_flags", make_res_rule_stream(bytes(m5_res), 16), "Mode 5 reserved flag bit set")

    # R8.74: Mode 5 mod_mode=2 with par_gain=0, plus Mode 4/5 mod_mode=2 without parent (App2-E1)
    m5_pg0 = bytes([5, (2 << 5), 0]) + struct.pack("<H", 1) + bytes([0]) + bytes(24)
    add("R8.74", "res_mode5_par_gain_0", make_res_rule_stream(m5_pg0, 16, ch=2, decorr=1), "Mode 5 mod_mode=2 with par_gain=0")
    m4_nop = bytes([4, (2 << 4), 1]) + struct.pack("<H", 1) + bytes([0]) + bytes(24)
    add("R8.74", "res_mode4_mod2_no_parent", make_res_rule_stream(m4_nop, 32, ch=1, decorr=0), "Mode 4 mod_mode=2 on mono channel without parent")
    m5_nop = bytes([5, (2 << 5), 1]) + struct.pack("<H", 1) + bytes([0]) + bytes(24)
    add("R8.74", "res_mode5_mod2_no_parent", make_res_rule_stream(m5_nop, 16, ch=1, decorr=0), "Mode 5 mod_mode=2 on mono channel without parent")

    # R8.75: Mode 4 initial scale 116 > 115
    bw = BitWriter()
    bw.write_bits(116, 7)
    mt4 = bw.finish()
    m4_sc = bytes([4, 0]) + struct.pack("<H", len(mt4)) + mt4 + bytes(24)
    add("R8.75", "res_mode4_scale_116", make_res_rule_stream(m4_sc, 32), "Mode 4 initial segment scale 116 > 115")

    # R8.76: Mode 5 rANS payload underrun (rans_words=0 on non-trivial signal)
    m5_und = bytearray(enc_res_mode5_fast([((i * 19) % 50) - 25 for i in range(64)], 0, 0, 6))
    mlen5u = struct.unpack_from("<H", m5_und, 2)[0]
    m5_und[4 + mlen5u : 4 + mlen5u + 3] = b"\x00\x00\x00"
    add("R8.76", "res_mode5_underrun", make_res_rule_stream(bytes(m5_und), 64), "Mode 5 rANS payload underrun")

    # --- 8.6 IEEE-754 Float Frames (R8.77-R8.81 + full Float32/Float64 App2-E2 coverage) ---
    add("R8.77", "float32_unknown_mode", make_single_frame_stream(rd.FMT_FLOAT32, 1, 16, b"\x05"), "Float32 unknown frame mode 0x05")
    add("R8.77", "float64_unknown_mode", make_single_frame_stream(rd.FMT_FLOAT64, 1, 16, b"\x05"), "Float64 unknown frame mode 0x05")
    add("R8.78", "float32_expshift_65", make_single_frame_stream(rd.FMT_FLOAT32, 1, 16, struct.pack("<BbI", 0x02, 65, 0)), "Float32 exp_shift=65 > 64")
    add("R8.78", "float32_expshift_neg65", make_single_frame_stream(rd.FMT_FLOAT32, 1, 16, struct.pack("<BbI", 0x02, -65, 0)), "Float32 exp_shift=-65 < -64")
    add("R8.78", "float64_expshift_81", make_single_frame_stream(rd.FMT_FLOAT64, 1, 16, struct.pack("<BbI", 0x01, 81, 0)), "Float64 exp_shift=81 > 80")
    add("R8.78", "float64_expshift_neg81", make_single_frame_stream(rd.FMT_FLOAT64, 1, 16, struct.pack("<BbI", 0x01, -81, 0)), "Float64 exp_shift=-81 < -80")
    add("R8.79", "float32_truncated_int_layer", make_single_frame_stream(rd.FMT_FLOAT32, 1, 16, struct.pack("<BbI", 0x02, 0, 999) + b"\x00\x00"), "Float32 truncated integer core layer")
    add("R8.79", "float64_truncated_int_layer", make_single_frame_stream(rd.FMT_FLOAT64, 1, 16, struct.pack("<BbI", 0x01, 0, 999) + b"\x00\x00"), "Float64 truncated integer core layer")

    int_z = b"\x00\x00\x00\x01"
    add("R8.80", "float32_mant_tz_25", make_single_frame_stream(rd.FMT_FLOAT32, 1, 16, struct.pack("<BbI", 0x02, 0, len(int_z)) + int_z + bytes([25])), "Float32 mant_tz=25 > 24")
    add("R8.80", "float64_mant_tz_54", make_single_frame_stream(rd.FMT_FLOAT64, 1, 16, struct.pack("<BbI", 0x01, 0, len(int_z)) + int_z + bytes([54])), "Float64 mant_tz=54 > 53")
    add("R8.81", "float32_truncated_tail", make_single_frame_stream(rd.FMT_FLOAT32, 1, 16, struct.pack("<BbI", 0x02, 0, len(int_z)) + int_z + bytes([0]) + struct.pack("<I", 500) + b"\x00"), "Float32 truncated mantissa tail")
    add("R8.81", "float64_truncated_tail", make_single_frame_stream(rd.FMT_FLOAT64, 1, 16, struct.pack("<BbI", 0x01, 0, len(int_z)) + int_z + bytes([0]) + struct.pack("<I", 500) + b"\x00"), "Float64 truncated mantissa tail")
    add("R8.81", "float64_truncated_hi_layer", make_single_frame_stream(rd.FMT_FLOAT64, 1, 16, struct.pack("<BbI", 0x01, 0, len(int_z)) + int_z + bytes([0]) + struct.pack("<II", 0, 500) + b"\x00"), "Float64 truncated hi residual layer")

    # --- 8.7 Hybrid Lossless Correction Sidecar (R8.82-R8.96) ---
    # Locate first CorrFrame and CorrFooter in hybrid_corr
    def find_corr_offsets(cb: bytes) -> Tuple[int, int]:
        pos = 62
        cf_off = -1
        ft_off = -1
        while pos < len(cb):
            ct = cb[pos]
            if ct == 0xFF:
                ft_off = pos
                break
            pl = struct.unpack_from("<Q", cb, pos + 1)[0]
            if ct == 0x11 and cf_off < 0:
                cf_off = pos
            pos += 9 + pl + 4
        assert cf_off >= 62 and ft_off > cf_off
        return cf_off, ft_off

    cf_off, ft_off = find_corr_offsets(hybrid_corr)
    hyb_ref = "vectors/v22_hybrid_lossy3.takx"

    cb = bytearray(hybrid_corr)
    cb[0:4] = b"BADX"
    add("R8.82", "corr_bad_magic", hybrid_takx, "Sidecar header magic != TKXC", corr_bytes=fix_corr_hdr_crc(cb), shared_takx_ref=hyb_ref)

    cb = bytearray(hybrid_corr)
    cb[58] ^= 0x01
    add("R8.83", "corr_bad_hdr_crc", hybrid_takx, "Sidecar header CRC-32 mismatch", corr_bytes=bytes(cb), shared_takx_ref=hyb_ref)

    cb = bytearray(hybrid_corr)
    cb[4] = 3
    add("R8.84", "corr_bad_version", hybrid_takx, "Sidecar version=3 != 2", corr_bytes=fix_corr_hdr_crc(cb), shared_takx_ref=hyb_ref)

    cb = bytearray(hybrid_corr)
    struct.pack_into("<I", cb, 8, 48000)  # mismatch vs 44100
    add("R8.85", "corr_sr_mismatch", hybrid_takx, "Sidecar SampleRate mismatch vs .takx", corr_bytes=fix_corr_hdr_crc(cb), shared_takx_ref=hyb_ref)

    # R8.86: Sidecar WaveMeta 64-bit wrap (head_len=4096, tail_len=2^64-4096)
    bad_wm = make_chunk(rd.CHUNK_WAVE_META, struct.pack("<QQ", 4096, (1 << 64) - 4096))
    cb_wm = hybrid_corr[:62] + bad_wm + hybrid_corr[cf_off:]
    add("R8.86", "corr_wavemeta_64bit_wrap", hybrid_takx, "Sidecar WaveMeta 64-bit head_len+tail_len wrap", corr_bytes=cb_wm, shared_takx_ref=hyb_ref)

    # R8.87: Unknown chunk type (0x42), forbidden AudioFrame (0x10), bad chunk CRC, and oversized chunk in .takxc (App2-E1)
    bad_unk = make_chunk(0x42, b"\x01\x02\x03")
    cb_unk = hybrid_corr[:cf_off] + bad_unk + hybrid_corr[cf_off:]
    add("R8.87", "corr_unknown_chunk", hybrid_takx, "Unknown chunk type 0x42 inside .takxc", corr_bytes=cb_unk, shared_takx_ref=hyb_ref)
    bad_0x10 = make_chunk(rd.CHUNK_AUDIO_FRAME, b"\x00" * 16)
    cb_0x10 = hybrid_corr[:cf_off] + bad_0x10 + hybrid_corr[cf_off:]
    add("R8.87", "corr_chunk_type_0x10", hybrid_takx, "AudioFrame chunk 0x10 forbidden inside .takxc", corr_bytes=cb_0x10, shared_takx_ref=hyb_ref)
    cb_crc = bytearray(hybrid_corr)
    cb_crc[cf_off + 12] ^= 0xFF
    add("R8.87", "corr_bad_chunk_crc", hybrid_takx, "Sidecar CorrFrame chunk CRC-32 mismatch", corr_bytes=bytes(cb_crc), shared_takx_ref=hyb_ref)
    bad_big = struct.pack("<BQ", rd.CHUNK_CORR_FRAME, (64 << 20) + 1) + b"\x00" * 16
    cb_big = hybrid_corr[:cf_off] + bad_big
    add("R8.87", "corr_oversized_chunk", hybrid_takx, "Sidecar CorrFrame exceeds 64 MiB safety limit", corr_bytes=cb_big, shared_takx_ref=hyb_ref)

    # R8.88: CorrFrame payload < 12 bytes
    short_cf = make_chunk(rd.CHUNK_CORR_FRAME, b"\x00" * 5)
    cb_scf = hybrid_corr[:cf_off] + short_cf + hybrid_corr[ft_off:]
    add("R8.88", "corr_frame_too_small", hybrid_takx, "Sidecar CorrFrame payload < 12 bytes", corr_bytes=cb_scf, shared_takx_ref=hyb_ref)

    # R8.89: CorrFrame start_sample mismatch
    cb = bytearray(hybrid_corr)
    pl = struct.unpack_from("<Q", cb, cf_off + 1)[0]
    struct.pack_into("<Q", cb, cf_off + 9, 99)
    struct.pack_into("<I", cb, cf_off + 9 + pl, crc32_ieee(bytes(cb[cf_off : cf_off + 9 + pl])))
    add("R8.89", "corr_frame_alignment", hybrid_takx, "Sidecar CorrFrame start_sample mismatch", corr_bytes=bytes(cb), shared_takx_ref=hyb_ref)

    # R8.90: Float32 sidecar correction channel rlen truncated
    f32_cf_off, f32_ft_off = find_corr_offsets(hybrid_f32_corr)
    f32_pl = struct.unpack_from("<Q", hybrid_f32_corr, f32_cf_off + 1)[0]
    f32_s, f32_n = struct.unpack_from("<QI", hybrid_f32_corr, f32_cf_off + 9)
    bad_f32_cf = make_chunk(rd.CHUNK_CORR_FRAME, struct.pack("<QII", f32_s, f32_n, 99999) + b"\x00\x00")
    cb_f32 = hybrid_f32_corr[:f32_cf_off] + bad_f32_cf + hybrid_f32_corr[f32_ft_off:]
    add("R8.90", "corr_float32_truncated_ch", hybrid_f32_takx, "Sidecar Float32 correction channel truncated", corr_bytes=cb_f32, shared_takx_ref="vectors/hybrid_float32_lossy2.takx")

    # R8.91: Missing CXKT footer
    add("R8.91", "corr_missing_footer", hybrid_takx, "Sidecar missing CXKT footer", corr_bytes=hybrid_corr[:ft_off], shared_takx_ref=hyb_ref)

    # R8.92: Bad CXKT footer magic with valid CRC, AND bad CXKT footer CRC (App2-E1)
    cb = bytearray(hybrid_corr)
    cb[ft_off + 61 : ft_off + 65] = b"BADF"
    add("R8.92", "corr_bad_footer_magic", hybrid_takx, "Sidecar footer magic != CXKT", corr_bytes=fix_corr_ftr_crc(cb, ft_off), shared_takx_ref=hyb_ref)
    cb_fcrc = bytearray(hybrid_corr)
    cb_fcrc[ft_off + 58] ^= 0xFF
    add("R8.92", "corr_bad_footer_crc", hybrid_takx, "Sidecar footer CRC-32 mismatch", corr_bytes=bytes(cb_fcrc), shared_takx_ref=hyb_ref)

    # R8.93: CorrFooter TotalSamples mismatch with valid CRC
    cb = bytearray(hybrid_corr)
    ts = struct.unpack_from("<Q", cb, ft_off + 1)[0]
    struct.pack_into("<Q", cb, ft_off + 1, ts + 1)
    add("R8.93", "corr_footer_count_mismatch", hybrid_takx, "Sidecar footer TotalSamples mismatch", corr_bytes=fix_corr_ftr_crc(cb, ft_off), shared_takx_ref=hyb_ref)

    # R8.94: Swapped sidecar from a different encode -> LossyMD5 mismatch
    add("R8.94", "corr_swapped_lossy_md5", hybrid_takx, "Wrong .takxc sidecar paired (LossyMD5 mismatch)", corr_bytes=hybrid_corr_other, shared_takx_ref=hyb_ref)

    # R8.95: OrigMD5 mismatch (flipped orig_md5 byte in footer with repaired CRC)
    cb = bytearray(hybrid_corr)
    cb[ft_off + 41] ^= 0xFF
    add("R8.95", "corr_bad_orig_md5", hybrid_takx, "Sidecar OrigMD5 mismatch with repaired footer CRC", corr_bytes=fix_corr_ftr_crc(cb, ft_off), shared_takx_ref=hyb_ref)

    # R8.96: Restored hybrid integer sample exceeds Int16 range (lossy=0 + corr=+40000 = 40000 > 32767)
    tx_z, _ = wrap_takx_frames(rd.FMT_INT16, 44100, 1, [(16, b"\x00\x00\x00\x01")], flags=rd.FLAG_LOSSY | rd.FLAG_HAS_MD5)
    ch_h = bytearray(62)
    ch_h[0:4] = b"TKXC"
    ch_h[4] = 2
    ch_h[5] = rd.FMT_INT16
    ch_h[6] = 16
    struct.pack_into("<IHQ", ch_h, 8, 44100, 1, 16)
    struct.pack_into("<I", ch_h, 58, crc32_ieee(bytes(ch_h[:58])))
    corr_ovf_body = b"\x00\x00\x00" + pack_simple_channel(enc_res_mode1(40000))
    cf_ovf = make_chunk(rd.CHUNK_CORR_FRAME, struct.pack("<QI", 0, 16) + corr_ovf_body)
    cf_ftr = bytearray(65)
    cf_ftr[0] = 0xFF
    struct.pack_into("<QQQ", cf_ftr, 1, 16, 1, 0)
    struct.pack_into("<I", cf_ftr, 57, crc32_ieee(bytes(cf_ftr[:57])))
    cf_ftr[61:65] = b"CXKT"
    add("R8.96", "corr_restored_int16_overflow", tx_z, "Restored hybrid Int16 sample exceeds [-32768, 32767]", corr_bytes=bytes(ch_h) + cf_ovf + bytes(cf_ftr))

    assert len(cases) == 111, f"Expected 111 invalid test cases covering R8.1-R8.96, got {len(cases)}"
    return cases


# Spec-defined expected diagnostic substrings per numbered rule R8.1-R8.96 (D7).
# Prevents recording a wrong check firing (e.g. R8.28 hitting metadata instead of missing footer).
RULE_EXPECTED_KEYWORDS: Dict[str, Tuple[str, ...]] = {
    "R8.1": ("truncated container header",),
    "R8.2": ("invalid file magic",),
    "R8.3": ("header crc-32 mismatch",),
    "R8.4": ("unsupported container version",),
    "R8.5": ("reserved header flags",),
    "R8.6": ("unknown sample format",),
    "R8.7": ("bits_per_sample mismatch",),
    "R8.8": ("stream parameters out of valid range",),
    "R8.9": ("stream parameters out of valid range",),
    "R8.10": ("invalid lossy quality",),
    "R8.11": ("truncated chunk",),
    "R8.12": ("chunk length exceeds safety limit",),
    "R8.13": ("frame crc-32 mismatch", "chunk crc-32 mismatch"),
    "R8.14": ("unknown container chunk type",),
    "R8.15": ("malformed wavemeta",),
    "R8.16": ("invalid tag entry lengths",),
    "R8.17": ("malformed empty seek table",),
    "R8.18": ("audio frame chunk too small",),
    "R8.19": ("invalid frame sample count",),
    "R8.20": ("non-contiguous frame sample index",),
    "R8.21": ("truncated stream footer",),
    "R8.22": ("invalid footer magic",),
    "R8.23": ("footer crc-32 mismatch",),
    "R8.24": ("decoded sample count does not match footer",),
    "R8.25": ("decoded frame count does not match footer",),
    "R8.26": ("md5 verification failed",),
    "R8.27": ("end sample is before start sample",),
    "R8.28": ("truncated file (missing footer)",),
    "R8.29": ("unknown container chunk type",),
    "R8.30": ("seek", "start"),
    "R8.31": ("non-contiguous",),
    "R8.32": ("ended before", "short", "truncated", "sample"),
    "R8.33": ("truncated integer frame", "truncated"),
    "R8.34": ("reserved",),
    "R8.35": ("frame_diff", "frame diff"),
    "R8.36": ("decorr",),
    "R8.37": ("decorr", "stereo"),
    "R8.38": ("decorr", "truncated"),
    "R8.39": ("decorr", "edge"),
    "R8.40": ("delay",),
    "R8.41": ("tap",),
    "R8.42": ("edge",),
    "R8.43": ("edge", "direction", "mode 7", "decorr"),
    "R8.44": ("cycle", "forest", "topological", "decorr"),
    "R8.45": ("post", "fir"),
    "R8.46": ("truncated", "channel"),
    "R8.47": ("nlms", "shift"),
    "R8.48": ("nlms", "reserved"),
    "R8.49": ("huber", "stage"),
    "R8.50": ("huber", "shift"),
    "R8.51": ("clamp", "range"),
    "R8.52": ("subframe",),
    "R8.53": ("subframe",),
    "R8.54": ("reserved", "subframe", "sf_flags"),
    "R8.55": ("dshift", "downshift"),
    "R8.56": ("lpc", "order"),
    "R8.57": ("lpc", "parcor", "nbytes", "exceeds", "truncated"),
    "R8.58": ("direct", "lpc", "group", "code"),
    "R8.59": ("parcor",),
    "R8.60": ("levinson", "overflow"),
    "R8.61": ("pitch", "ltp", "lag"),
    "R8.62": ("sparse",),
    "R8.63": ("residual", "truncated", "length"),
    "R8.64": ("cross-channel", "parent", "nlms"),
    "R8.65": ("safety limit", "overflow", "exceeds"),
    "R8.66": ("range", "overflow", "int16"),
    "R8.67": ("residual", "mode"),
    "R8.68": ("constant", "truncated"),
    "R8.69": ("rice", "quotient"),
    "R8.70": ("freq", "sum", "rans"),
    "R8.71": ("initial state",),
    "R8.72": ("reserved", "parametricggdrans", "mod_mode"),
    "R8.73": ("reserved", "fastrans16", "mod_mode"),
    "R8.74": ("par_gain", "parent"),
    "R8.75": ("init mode", "mode transition", "scale"),
    "R8.76": ("underrun", "truncated"),
    "R8.77": ("float", "mode"),
    "R8.78": ("exponent shift", "exp_shift"),
    "R8.79": ("integer layer", "truncated"),
    "R8.80": ("mant_tz",),
    "R8.81": ("tail", "hi body", "hi len", "truncated"),
    "R8.82": ("magic", "tkxc", "correction"),
    "R8.83": ("header crc", "crc"),
    "R8.84": ("version", "parameter", "format", "channels", "sample rate"),
    "R8.85": ("mismatch", "do not match", "match"),
    "R8.86": ("wavemeta", "wave"),
    "R8.87": ("unknown", "chunk", "crc", "safety limit", "exceeds", "takxc"),
    "R8.88": ("corrframe", "too small", "truncated", "correction"),
    "R8.89": ("alignment", "mismatch", "frame"),
    "R8.90": ("truncated", "float", "correction"),
    "R8.91": ("footer", "truncated", "missing"),
    "R8.92": ("footer", "magic", "crc"),
    "R8.93": ("sample/frame count mismatch", "count mismatch"),
    "R8.94": ("lossy md5", "md5", "wrong"),
    "R8.95": ("orig", "md5", "lossless"),
    "R8.96": ("range", "overflow", "int16"),
}


def resolve_takc(explicit: Optional[str]) -> Path:
    candidates: List[Path] = []
    if explicit:
        candidates.append(Path(explicit))
    for rel in (
        "build/bin/takc.exe",
        "build/bin/Release/takc.exe",
        "build/bin/takc",
        "takc.exe",
        "takc",
    ):
        candidates.append(ROOT / rel)
    for p in candidates:
        if p.is_file():
            return p.resolve()
    raise FileNotFoundError("Could not locate built takc binary.")


def run_takc(takc: Path, args: List[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run([str(takc), *args], capture_output=True, text=True)


def extract_error_needle(stderr: str) -> str:
    """Extract the full diagnostic message from takc stderr without breaking on slashes like 'sample/frame'."""
    for line in stderr.splitlines():
        s = line.strip()
        if s.startswith("Error:"):
            s = s[len("Error:") :].strip()
            # Only strip a genuine trailing filesystem path suffix, never prose slashes like 'sample/frame'.
            s = re.sub(r":\s*(?:[A-Za-z]:\\|/tmp/|/var/|/home/|/Users/|tests[\\/]).*$", "", s).strip()
            return s
    return stderr.strip().splitlines()[-1] if stderr.strip() else ""


def snapshot_pinned_dir(pinned: Path) -> Dict[str, str]:
    if not pinned.is_dir() or not (pinned / "manifest.json").is_file():
        raise RuntimeError(f"Pinned release vector directory missing: {pinned}")
    return {
        str(p.relative_to(pinned).as_posix()): sha256_file(p)
        for p in sorted(pinned.rglob("*"))
        if p.is_file()
    }


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate TAK-X conformance vectors.")
    parser.add_argument("--takc", help="Path to built takc binary.")
    args = parser.parse_args()
    takc = resolve_takc(args.takc)

    # Refuse to ever overwrite or modify pinned v2.1.1 release vectors (N5 / D2).
    if PINNED_DIR.resolve() in (VEC_DIR.resolve(), INV_DIR.resolve()) or PINNED_DIR.resolve() in VEC_DIR.resolve().parents:
        raise RuntimeError(f"Refusing to write into pinned release vector directory: {PINNED_DIR}")
    pinned_before = snapshot_pinned_dir(PINNED_DIR)

    if VEC_DIR.exists():
        shutil.rmtree(VEC_DIR)
    if INV_DIR.exists():
        shutil.rmtree(INV_DIR)
    VEC_DIR.mkdir(parents=True, exist_ok=True)
    INV_DIR.mkdir(parents=True, exist_ok=True)

    # 1. Encoder-driven valid vectors (vectors whose inputs diverged from v2.1.1 use distinct v22_ names, D2/N5)
    valid_specs = [
        ("int8_mono_p0", synth_int8_mono(), ["-e", "-x", "-p0", "-tn1", "-overwrite"], None, ["int8", "mono"]),
        ("v22_int16_stereo_p2", synth_int16_stereo(2048, False), ["-e", "-x", "-p2", "-tn1", "-overwrite"], None, ["int16", "stereo", "res_mode_5"]),
        ("v22_int16_stereo_p4m_clip", synth_int16_stereo(2048, True), ["-e", "-x", "-p4m", "-tn1", "-overwrite"], None, ["int16", "range_clamp", "huber_nlms"]),
        ("int24_stereo_p3", synth_int24_stereo(), ["-e", "-x", "-p3", "-tn1", "-overwrite"], None, ["int24", "stereo"]),
        ("int32_mono_p1", synth_int32_mono(), ["-e", "-x", "-p1", "-tn1", "-overwrite"], None, ["int32", "mono"]),
        ("v22_float32_special", synth_float32_special(512, False), ["-e", "-x", "-p2", "-tn1", "-overwrite"], None, ["float32", "float_special_bits"]),
        ("v22_float64_special", synth_float64_special(256, False), ["-e", "-x", "-p2", "-tn1", "-overwrite"], None, ["float64", "float_special_bits", "float64_snan"]),
        ("float32_multiframe", synth_float32_special(12000, True), ["-e", "-x", "-p0", "-tn1", "-overwrite"], None, ["float32", "multiframe"]),
        ("float64_multiframe", synth_float64_special(12000, True), ["-e", "-x", "-p0", "-tn1", "-overwrite"], None, ["float64", "multiframe"]),
        ("multich_6ch_p2", synth_multich_6ch(), ["-e", "-x", "-p2", "-tn1", "-overwrite"], None, ["multich_6ch", "decorr_4", "all_zero_ch"]),
        ("v22_hybrid_lossy3", synth_int16_stereo(2048, False, broadband=True), ["-e", "-x", "-p2", "-lossy3", "-c", "-tn1", "-overwrite"], "256:1280", ["hybrid_int16", "nonzero_correction"]),
        ("hybrid_float32_lossy2", synth_float32_special(2048, broadband=True), ["-e", "-x", "-p1", "-lossy2", "-c", "-tn1", "-overwrite"], None, ["hybrid_float32", "nonzero_correction"]),
        ("hybrid_float64_lossy2", synth_float64_special(2048, broadband=True), ["-e", "-x", "-p1", "-lossy2", "-c", "-tn1", "-overwrite"], None, ["hybrid_float64", "nonzero_correction"]),
        ("hybrid_multiframe_seek", synth_int16_stereo(18000, False, broadband=True), ["-e", "-x", "-p0", "-lossy3", "-c", "-tn1", "-overwrite"], "4000:12000", ["hybrid_int16", "multiframe", "seek_cross_frame", "nonzero_correction"]),
        ("v22_seek_multiframe_p0", synth_int16_stereo(18000, False), ["-e", "-x", "-p0", "-tn1", "-overwrite"], "4000:12000", ["multiframe", "seek_cross_frame"]),
    ]

    manifest_valid: List[Dict[str, object]] = []
    hybrid_corr_other_bytes = b""

    with tempfile.TemporaryDirectory(prefix="takx_conf_gen_") as td:
        tmp = Path(td)

        # Generate a second unrelated hybrid sidecar (same params, different audio) for R8.94 swapped test
        other_wav = tmp / "other_hyb.wav"
        other_wav.write_bytes(synth_int16_stereo(2048, hard_clip=True, broadband=False))
        other_tx = tmp / "other_hyb.takx"
        p_o = run_takc(takc, ["-e", "-x", "-p1", "-lossy3", "-c", "-tn1", "-overwrite", str(other_wav), str(other_tx)])
        if p_o.returncode != 0:
            raise RuntimeError(f"Failed generating other hybrid: {p_o.stderr}")
        hybrid_corr_other_bytes = (tmp / "other_hyb.takxc").read_bytes()

        for name, wav_bytes, enc_flags, seek_spec, features in valid_specs:
            wav_in = tmp / f"{name}.wav"
            wav_in.write_bytes(wav_bytes)
            takx_out = VEC_DIR / f"{name}.takx"
            proc = run_takc(takc, [*enc_flags, str(wav_in), str(takx_out)])
            if proc.returncode != 0:
                raise RuntimeError(f"takc encode failed for {name}: {proc.stderr}")

            is_hybrid = "-c" in enc_flags
            corr_out = VEC_DIR / f"{name}.takxc"

            dec_wav = tmp / f"{name}_dec.wav"
            p_dec = run_takc(takc, ["-d", "-overwrite", str(takx_out), str(dec_wav)])
            if p_dec.returncode != 0 or dec_wav.read_bytes() != wav_bytes:
                raise RuntimeError(f"takc roundtrip mismatch for {name}: {p_dec.stderr}")

            # Verify independent reference decoder bit-exact match
            ref_res = rd.decode_takx_bytes(takx_out.read_bytes(), corr_out.read_bytes() if is_hybrid else None)
            if ref_res.wav_bytes != wav_bytes:
                raise RuntimeError(f"reference_decoder WAV mismatch for {name}")

            entry: Dict[str, object] = {
                "name": name,
                "takx": f"vectors/{name}.takx",
                "takx_sha256": sha256_file(takx_out),
                "takx_bytes": takx_out.stat().st_size,
                "expected_wav_sha256": sha256_bytes(wav_bytes),
                "expected_wav_bytes": len(wav_bytes),
                "hybrid": is_hybrid,
                "features": features,
            }

            if is_hybrid:
                if not corr_out.is_file():
                    raise RuntimeError(f"Missing sidecar {corr_out}")
                lossy_wav = tmp / f"{name}_lossy.wav"
                p_noc = run_takc(takc, ["-d", "-noc", "-overwrite", str(takx_out), str(lossy_wav)])
                if p_noc.returncode != 0:
                    raise RuntimeError(f"takc -noc failed for {name}: {p_noc.stderr}")
                lossy_sha = sha256_file(lossy_wav)
                if lossy_sha == entry["expected_wav_sha256"]:
                    raise RuntimeError(f"Hybrid vector {name} has ZERO correction (lossy == lossless)!")
                ref_lossy = rd.decode_takx_bytes(takx_out.read_bytes(), None)
                if sha256_bytes(ref_lossy.wav_bytes) != lossy_sha:
                    raise RuntimeError(f"reference_decoder lossy mismatch for {name}")
                entry["takxc"] = f"vectors/{name}.takxc"
                entry["takxc_sha256"] = sha256_file(corr_out)
                entry["takxc_bytes"] = corr_out.stat().st_size
                entry["expected_lossy_wav_sha256"] = lossy_sha

            if seek_spec:
                seek_wav = tmp / f"{name}_seek.wav"
                p_seek = run_takc(takc, ["-d", f"--seek={seek_spec}", "-overwrite", str(takx_out), str(seek_wav)])
                if p_seek.returncode != 0:
                    raise RuntimeError(f"takc --seek failed for {name}: {p_seek.stderr}")
                s_lo, s_hi = (int(x) for x in seek_spec.split(":"))
                exp_pcm_slice = wav_bytes[44 + s_lo * 4 : 44 + s_hi * 4]
                if seek_wav.read_bytes()[44:] != exp_pcm_slice:
                    raise RuntimeError(f"Seek slice mismatch for {name}")
                ref_seek = rd.decode_takx_bytes(
                    takx_out.read_bytes(), corr_out.read_bytes() if is_hybrid else None, (s_lo, s_hi)
                )
                if ref_seek.pcm_bytes != exp_pcm_slice:
                    raise RuntimeError(f"reference_decoder seek mismatch for {name}")
                entry["seek_range"] = seek_spec
                entry["expected_seek_pcm_sha256"] = sha256_bytes(exp_pcm_slice)

            manifest_valid.append(entry)

        # 2. Hand-crafted valid feature vectors
        for name, tx_bytes, wav_bytes, features, is_synth in build_handcrafted_valid_vectors():
            takx_out = VEC_DIR / f"{name}.takx"
            takx_out.write_bytes(tx_bytes)
            dec_wav = tmp / f"{name}_dec.wav"
            p_dec = run_takc(takc, ["-d", "-overwrite", str(takx_out), str(dec_wav)])
            if p_dec.returncode != 0:
                raise RuntimeError(f"takc failed on handcrafted valid vector {name}: {p_dec.stderr}")
            if dec_wav.read_bytes() != wav_bytes:
                raise RuntimeError(f"takc vs reference_decoder WAV mismatch on handcrafted vector {name}")
            p_ver = run_takc(takc, ["-t", str(takx_out)])
            if p_ver.returncode != 0:
                raise RuntimeError(f"takc -t failed on handcrafted valid vector {name}: {p_ver.stderr}")
            entry = {
                "name": name,
                "takx": f"vectors/{name}.takx",
                "takx_sha256": sha256_bytes(tx_bytes),
                "takx_bytes": len(tx_bytes),
                "expected_wav_sha256": sha256_bytes(wav_bytes),
                "expected_wav_bytes": len(wav_bytes),
                "hybrid": False,
                "synthetic": is_synth,
                "features": features,
            }
            manifest_valid.append(entry)

        # 3. Invalid vectors covering ALL 96 numbered rules R8.1-R8.96 (+ App2-E1/E2 sub-conditions)
        inv_cases = build_all_96_invalid_vectors(
            base_takx=(VEC_DIR / "v22_int16_stereo_p2.takx").read_bytes(),
            seek_takx=(VEC_DIR / "v22_seek_multiframe_p0.takx").read_bytes(),
            hybrid_takx=(VEC_DIR / "v22_hybrid_lossy3.takx").read_bytes(),
            hybrid_corr=(VEC_DIR / "v22_hybrid_lossy3.takxc").read_bytes(),
            hybrid_corr_other=hybrid_corr_other_bytes,
            hybrid_f32_takx=(VEC_DIR / "hybrid_float32_lossy2.takx").read_bytes(),
            hybrid_f32_corr=(VEC_DIR / "hybrid_float32_lossy2.takxc").read_bytes(),
            f32_takx=(VEC_DIR / "v22_float32_special.takx").read_bytes(),
            f64_takx=(VEC_DIR / "v22_float64_special.takx").read_bytes(),
        )

        manifest_invalid: List[Dict[str, object]] = []
        for ic in inv_cases:
            rule = str(ic["rule"])
            name = str(ic["name"])
            tx_bytes = ic["takx_bytes"]
            corr_bytes = ic["corr_bytes"]
            seek_spec = ic["seek"]
            shared_ref = ic["shared_takx_ref"]

            if shared_ref is not None:
                takx_rel = str(shared_ref)
                takx_path = CONF_DIR / takx_rel
                takx_sha = sha256_file(takx_path)
            else:
                takx_rel = f"invalid/{name}.takx"
                takx_path = CONF_DIR / takx_rel
                takx_path.write_bytes(tx_bytes)
                takx_sha = sha256_bytes(tx_bytes)

            corr_rel = None
            corr_sha = None
            if corr_bytes is not None:
                corr_rel = f"invalid/{name}.takxc"
                corr_path = CONF_DIR / corr_rel
                corr_path.write_bytes(corr_bytes)
                corr_sha = sha256_bytes(corr_bytes)

            # Verify independent reference decoder triggers the EXACT rule ID!
            sr_tuple = None
            if seek_spec:
                a, b_s = str(seek_spec).split(":", 1)
                sr_tuple = (int(a), int(b_s) if b_s else None)
            try:
                rd.decode_takx_bytes(takx_path.read_bytes(), corr_bytes, sr_tuple)
                raise RuntimeError(f"reference_decoder ACCEPTED invalid vector {name} ({rule})!")
            except rd.TakxFormatError as exc:
                if exc.rule != rule:
                    raise RuntimeError(
                        f"reference_decoder on {name}: expected {rule}, got {exc.rule} ({exc.detail})"
                    )

            # Run takc -d (and -t when non-seek) to confirm exit code == 1 and capture exact error phrase
            out_wav = tmp / f"inv_{name}.wav"
            d_cmd = ["-d", "-overwrite"]
            if seek_spec:
                d_cmd.append(f"--seek={seek_spec}")
            if corr_rel is not None:
                d_cmd.append(f"-c={CONF_DIR / corr_rel}")
            d_cmd += [str(takx_path), str(out_wav)]
            p_d = run_takc(takc, d_cmd)
            if p_d.returncode != 1:
                raise RuntimeError(
                    f"takc -d on invalid/{name} ({rule}) exited {p_d.returncode} (expected 1)! stderr={p_d.stderr!r}"
                )
            needle = extract_error_needle(p_d.stderr)
            if not needle or len(needle) < 15 or needle.strip() == "TAK-X":
                raise RuntimeError(
                    f"takc -d produced overly short/generic needle '{needle}' on invalid/{name} ({rule}); stderr={p_d.stderr!r}"
                )
            exp_kws = RULE_EXPECTED_KEYWORDS.get(rule)
            if not exp_kws or not any(kw in needle.lower() for kw in exp_kws):
                raise RuntimeError(
                    f"takc -d on invalid/{name} ({rule}) fired unexpected diagnostic '{needle}' "
                    f"(expected one of {exp_kws})"
                )

            if not seek_spec:
                t_cmd = ["-t"]
                if corr_rel is not None:
                    t_cmd.append(f"-c={CONF_DIR / corr_rel}")
                t_cmd.append(str(takx_path))
                p_t = run_takc(takc, t_cmd)
                if p_t.returncode != 1 or needle.lower() not in p_t.stderr.lower():
                    raise RuntimeError(
                        f"takc -t mismatch on invalid/{name} ({rule}): rc={p_t.returncode}, "
                        f"expected '{needle}' in {p_t.stderr!r}"
                    )

            inv_entry: Dict[str, object] = {
                "name": name,
                "spec_rule": rule,
                "takx": takx_rel,
                "takx_sha256": takx_sha,
                "expected_error": needle,
                "reason": str(ic["reason"]),
            }
            if corr_rel is not None:
                inv_entry["takxc"] = corr_rel
                inv_entry["takxc_sha256"] = corr_sha
            if seek_spec is not None:
                inv_entry["seek"] = str(seek_spec)
            manifest_invalid.append(inv_entry)

    manifest = {
        "format": "TAK-X TKX2 / v2.1",
        "generator": "tests/conformance/generate_vectors.py",
        "valid": manifest_valid,
        "invalid": manifest_invalid,
    }
    MANIFEST_PATH.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8", newline="\n")
    if snapshot_pinned_dir(PINNED_DIR) != pinned_before:
        raise RuntimeError(f"Pinned release directory {PINNED_DIR} was modified unexpectedly!")
    print(f"Generated and double-verified {len(manifest_valid)} valid and {len(manifest_invalid)} invalid conformance vectors (R8.1-R8.96).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
