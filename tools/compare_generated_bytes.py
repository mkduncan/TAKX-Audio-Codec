#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Byte-exact comparison across 10,000 deterministic generated inputs vs previous release.

Uses two isolated `multiprocessing` (`spawn`) worker pools so the previous release's
`libtakx` and the candidate's `libtakx` never occupy the same process address space.
Indices `0 .. 3534` guarantee 505 multi-channel (`>= 2` ch) multi-frame (`>= 2` real
encoded frames verified from the `.takx` stream footer) inputs for each of the seven
presets (`-p0`, `-p1`, `-p2`, `-p2e`, `-p3`, `-p4`, `-p4m`), including 44.1/48 kHz
full-length frames on `-p3`/`-p4`/`-p4m`; indices `3535+` cover edge lengths (`1..512`),
mono, multi-channel, and `96000` Hz across all 6 sample formats. Compares full 64-hex
SHA-256 digests and lengths (plus an optional `takc` CLI spot-check), checks any
differing preset against explicit structured declarations in `CHANGELOG.md`, and fails
on any unlisted difference, when `count < min_count`, or when any preset has fewer than
`min_mc_mf_per_preset` (default 500) multi-channel multi-frame encoded outputs.
"""

from __future__ import annotations

import argparse
import array
import hashlib
import io
import json
import math
import multiprocessing
import os
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = Path(__file__).resolve().parent
PY_BINDINGS = ROOT / "bindings" / "python"
for _p in (str(TOOLS_DIR), str(PY_BINDINGS)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

from bench_public import canonical_wav_bytes, sha256_file
from compare_corpus_bytes import parse_changelog_byte_changes, read_version_string

ALL_PRESETS: tuple[tuple[str, int, bool, bool], ...] = (
    ("p0", 0, False, False),
    ("p1", 1, False, False),
    ("p2", 2, False, False),
    ("p2e", 2, True, False),
    ("p3", 3, False, False),
    ("p4", 4, False, False),
    ("p4m", 4, True, True),
)
ALL_PRESET_LABELS: tuple[str, ...] = tuple(p[0] for p in ALL_PRESETS)

# Dedicated multi-channel (>=2 ch) + multi-frame (>=2 encoded frames) block.
MC_MF_SLOTS_PER_PRESET = 505
MC_MF_COUNT = len(ALL_PRESETS) * MC_MF_SLOTS_PER_PRESET  # 3,535

# Weighted preset table for edge-length/mono/96 kHz tail indices >= MC_MF_COUNT.
PRESET_SCHEDULE: tuple[tuple[str, int, bool, bool], ...] = (
    *[("p0", 0, False, False)] * 25,
    *[("p1", 1, False, False)] * 20,
    *[("p2", 2, False, False)] * 16,
    *[("p2e", 2, True, False)] * 4,
    *[("p3", 3, False, False)] * 15,
    *[("p4", 4, False, False)] * 10,
    *[("p4m", 4, True, True)] * 10,
)

FORMAT_IDS: tuple[int, ...] = (0, 1, 2, 3, 4, 5)  # INT8, INT16, INT24, INT32, FLOAT32, FLOAT64
FORMAT_NAMES: dict[int, str] = {
    0: "INT8",
    1: "INT16",
    2: "INT24",
    3: "INT32",
    4: "FLOAT32",
    5: "FLOAT64",
}
CHANNELS_TABLE: tuple[int, ...] = (1, 2, 2, 1, 2, 3, 2, 4, 6, 2)
MC_CHANNELS_TABLE: tuple[int, ...] = (2, 2, 2, 2, 3, 4, 6)
SAMPLE_RATES: tuple[int, ...] = (8000, 16000, 22050, 44100, 48000, 96000)
LOW_HIGH_SRS: tuple[int, ...] = (8000, 16000)
STD_SRS: tuple[int, ...] = (8000, 16000, 22050, 44100, 48000)
AUDIO_SRS: tuple[int, ...] = (44100, 48000)
MF_DELTAS_STD: tuple[int, ...] = (1, 32, 64, 129, 257, 513)
MF_DELTAS_LONG: tuple[int, ...] = (1, 32, 64, 257)
EDGE_LENGTHS: tuple[int, ...] = (
    1, 2, 3, 4, 7, 8, 15, 16, 17, 31, 32, 33, 48, 63, 64, 65, 96,
    127, 128, 129, 192, 255, 256, 257, 320, 384, 448, 511, 512,
)

# TAK-X footer layout (see src/takx/takx_c.cpp):
# [0]=0xFF, [1..8]=total_samples, [9..16]=total_frames, [17..24]=seek_offset,
# [25..40]=md5, [41..44]=crc32, [45..48]="2XKT"
TAKX_FOOTER_SIZE = 49
TAKX_FOOTER_TYPE = 0xFF
TAKX_FOOTER_MAGIC = b"2XKT"

_SINE_LUT_SIZE = 2048
_SINE_LUT_MASK = _SINE_LUT_SIZE - 1
_SINE_LUT: tuple[float, ...] = tuple(
    math.sin(2.0 * math.pi * i / _SINE_LUT_SIZE) for i in range(_SINE_LUT_SIZE)
)


def base_frame_samples_for(preset_int: int, max_comp: bool, sample_rate: int, fmt_id: int) -> int:
    """Exact Python mirror of codec_detail::compute_base_frame_samples (src/takx/takx_encode.cpp)."""
    p = max(0, min(4, preset_int))
    if p == 0:
        base = 8192
    elif p == 1:
        base = 12288
    elif p == 2:
        base = 16384
    else:
        base = 49152 if max_comp else 32768
    if sample_rate > 96000:
        base = 24576 if p >= 3 else min(65536, (base * 3) // 2)
    elif sample_rate > 48000:
        base = min(49152, (base * 5) // 4)
    elif p >= 3 and sample_rate <= 16000:
        base = 8192
    if p >= 3 and fmt_id in (4, 5):  # FLOAT32, FLOAT64
        base = min(base, 8192 if p >= 4 else 24576)
    return base


def read_takx_footer_total_frames(encoded: bytes) -> int:
    """Extract total_frames from a TAK-X stream footer (raises ValueError if malformed)."""
    if len(encoded) < TAKX_FOOTER_SIZE:
        raise ValueError(f"TAK-X stream too short for footer ({len(encoded)} < {TAKX_FOOTER_SIZE})")
    base = len(encoded) - TAKX_FOOTER_SIZE
    if encoded[base] != TAKX_FOOTER_TYPE:
        raise ValueError(f"Invalid TAK-X footer type byte: 0x{encoded[base]:02X}")
    if encoded[-4:] != TAKX_FOOTER_MAGIC:
        raise ValueError(f"Invalid TAK-X footer magic: {encoded[-4:]!r}")
    return int(struct.unpack_from("<Q", encoded, base + 9)[0])


def _mix64(x: int) -> int:
    x &= 0xFFFFFFFFFFFFFFFF
    x = ((x ^ (x >> 30)) * 0xBF58476D1CE4E5B9) & 0xFFFFFFFFFFFFFFFF
    x = ((x ^ (x >> 27)) * 0x94D049BB133111EB) & 0xFFFFFFFFFFFFFFFF
    x = (x ^ (x >> 31)) & 0xFFFFFFFFFFFFFFFF
    return x


def _pack_array_le(typecode: str, vals: list[int] | list[float]) -> bytes:
    arr = array.array(typecode, vals)
    if sys.byteorder != "little":
        arr.byteswap()
    return arr.tobytes()


def _make_pcm(
    fmt_id: int,
    channels: int,
    n_frames: int,
    waveform: int,
    seed: int,
) -> bytes:
    total = n_frames * channels
    st = _mix64(seed)
    lut = _SINE_LUT
    mask = _SINE_LUT_MASK

    def next_u32() -> int:
        nonlocal st
        st = (st + 0x9E3779B97F4A7C15) & 0xFFFFFFFFFFFFFFFF
        return _mix64(st) & 0xFFFFFFFF

    if fmt_id == 0:  # uint8 [0..255]
        if waveform == 0:
            return b"\x80" * total
        if waveform == 1:
            return bytes([128 + ((seed % 61) - 30)]) * total
        if waveform == 8:
            row = bytes(255 if (ch & 1) == 0 else 0 for ch in range(channels))
            inv = bytes(0 if (ch & 1) == 0 else 255 for ch in range(channels))
            pair = row + inv
            out = bytearray(pair * (n_frames // 2))
            if n_frames & 1:
                out.extend(row)
            return bytes(out)
        if waveform == 10:
            half = n_frames // 2
            return (b"\x24" * (half * channels)) + (b"\xdc" * ((n_frames - half) * channels))
        if waveform == 11:
            return (b"\x00\xff" * ((total + 1) // 2))[:total]
        buf = bytearray(total)
        if waveform == 2:
            for fr in range(n_frames):
                base = fr * 3 + seed
                off = fr * channels
                for ch in range(channels):
                    buf[off + ch] = (base + ch * 17) & 0xFF
        elif waveform == 3:
            for i in range(total):
                buf[i] = 128
            imp = seed % max(1, n_frames)
            for ch in range(channels):
                buf[imp * channels + ch] = 255
        elif waveform == 4:
            step0 = max(1, int(round((200.0 + (seed % 700)) * _SINE_LUT_SIZE / 44100.0)))
            ch_off = [int(round(ch * 55.0 * _SINE_LUT_SIZE / 44100.0)) for ch in range(channels)]
            for fr in range(n_frames):
                ph = fr * step0
                off = fr * channels
                for ch in range(channels):
                    v = int(128.0 + 110.0 * lut[(ph + ch_off[ch]) & mask])
                    buf[off + ch] = 0 if v < 0 else (255 if v > 255 else v)
        elif waveform == 5:
            for fr in range(n_frames):
                p = int((0.005 * fr + 0.0001 * fr * fr) * _SINE_LUT_SIZE)
                off = fr * channels
                for ch in range(channels):
                    v = int(128.0 + 100.0 * lut[(p + ch * 266) & mask])
                    buf[off + ch] = 0 if v < 0 else (255 if v > 255 else v)
        elif waveform == 6:
            # Deterministic fast block hash noise (4 bytes per call)
            i = 0
            while i < total:
                w = next_u32()
                buf[i] = w & 0xFF
                if i + 1 < total:
                    buf[i + 1] = (w >> 8) & 0xFF
                if i + 2 < total:
                    buf[i + 2] = (w >> 16) & 0xFF
                if i + 3 < total:
                    buf[i + 3] = (w >> 24) & 0xFF
                i += 4
        elif waveform == 7:
            for fr in range(n_frames):
                off = fr * channels
                for ch in range(channels):
                    v = 128 + ((int(next_u32() % 17) - 8) + ((fr * 2 + ch) % 9 - 4))
                    buf[off + ch] = 0 if v < 0 else (255 if v > 255 else v)
        else:  # waveform == 9
            sbyte = seed & 0xFF
            for i in range(total):
                buf[i] = sbyte if (next_u32() & 15) == 0 else 128
        return bytes(buf)

    if fmt_id in (1, 2, 3):  # signed int16, int24, int32
        bits = 8 * fmt_id + 8
        max_pos = (1 << (bits - 1)) - 1
        min_neg = -(1 << (bits - 1))

        def _pack_signed(vals: list[int]) -> bytes:
            if fmt_id == 1:
                return _pack_array_le("h", vals)
            if fmt_id == 3:
                return _pack_array_le("i", vals)
            out = bytearray(total * 3)
            off = 0
            for v in vals:
                u = v & 0xFFFFFF
                out[off] = u & 0xFF
                out[off + 1] = (u >> 8) & 0xFF
                out[off + 2] = (u >> 16) & 0xFF
                off += 3
            return bytes(out)

        if waveform == 0:
            return b"\x00" * (total * (fmt_id + 1))
        if waveform == 1:
            c = ((int(next_u32() % 1000) - 500) * (max_pos // 2048))
            return _pack_signed([c] * total)
        if waveform == 10:
            half = n_frames // 2
            hi = max_pos // 3
            lo = -(max_pos // 3)
            return _pack_signed(([lo] * (half * channels)) + ([hi] * ((n_frames - half) * channels)))
        if waveform == 11:
            pair = [max_pos if ((i + seed) & 1) == 0 else min_neg for i in range(2)]
            vals = pair * (total // 2)
            if total & 1:
                vals.append(pair[0])
            return _pack_signed(vals)

        vals = [0] * total
        if waveform == 2:
            step = max(1, max_pos // max(1, n_frames))
            ch_offsets = [ch * 13 for ch in range(channels)]
            for fr in range(n_frames):
                base = min_neg + ((fr * step) % max_pos)
                off = fr * channels
                for ch in range(channels):
                    v = base + ch_offsets[ch]
                    vals[off + ch] = min_neg if v < min_neg else (max_pos if v > max_pos else v)
        elif waveform == 3:
            imp_fr = seed % max(1, n_frames)
            off = imp_fr * channels
            for ch in range(channels):
                vals[off + ch] = max_pos if (ch & 1) == 0 else min_neg
        elif waveform == 4:
            step0 = max(1, int(round((180.0 + (seed % 900)) * _SINE_LUT_SIZE / 44100.0)))
            step1 = max(1, int(round((440.0 + ((seed * 37) % 1800)) * _SINE_LUT_SIZE / 44100.0)))
            s0_amp = max_pos * 0.55
            s1_amp = max_pos * 0.30
            for fr in range(n_frames):
                a = s0_amp * lut[(fr * step0) & mask]
                b = s1_amp * lut[(fr * step1) & mask]
                vp = int(a + b)
                vn = int(a - b)
                vp = min_neg if vp < min_neg else (max_pos if vp > max_pos else vp)
                vn = min_neg if vn < min_neg else (max_pos if vn > max_pos else vn)
                off = fr * channels
                for ch in range(channels):
                    vals[off + ch] = vp if (ch & 1) == 0 else vn
        elif waveform == 5:
            amp = max_pos * 0.75
            for fr in range(n_frames):
                idx_s = int((0.03 * fr + 0.0002 * fr * fr) * (_SINE_LUT_SIZE / (2.0 * math.pi)))
                vp = int(amp * lut[idx_s & mask])
                vc = int(amp * lut[(idx_s + (_SINE_LUT_SIZE // 4)) & mask])
                off = fr * channels
                for ch in range(channels):
                    vals[off + ch] = vp if (ch & 1) == 0 else vc
        elif waveform == 6:
            shift = 32 - bits
            full_range = 1 << bits
            for i in range(total):
                raw = next_u32() >> shift if shift > 0 else next_u32()
                if raw > max_pos:
                    raw -= full_range
                vals[i] = raw
        elif waveform == 7:
            prev = [0] * channels
            scale = max(1, max_pos // 65536)
            for fr in range(n_frames):
                off = fr * channels
                for ch in range(channels):
                    n = (int(next_u32() % 65536) - 32768) * scale
                    v = (prev[ch] * 3) // 4 + n // 2
                    v = min_neg if v < min_neg else (max_pos if v > max_pos else v)
                    prev[ch] = v
                    vals[off + ch] = v
        elif waveform == 8:
            step = max(1, int(round(0.04 * _SINE_LUT_SIZE)))
            for fr in range(n_frames):
                s = lut[(fr * step) & mask] * 2.5
                v = max_pos if s >= 1.0 else (min_neg if s <= -1.0 else int(s * max_pos))
                vn = max(min_neg, min(max_pos, -v))
                off = fr * channels
                for ch in range(channels):
                    vals[off + ch] = v if (ch & 1) == 0 else vn
        else:  # waveform == 9
            hp = max_pos // 2
            hn = -hp
            for i in range(total):
                if (next_u32() & 31) == 0:
                    vals[i] = hp if (next_u32() & 1) else hn
        return _pack_signed(vals)

    # FLOAT32 (fmt_id == 4) or FLOAT64 (fmt_id == 5)
    is_f32 = fmt_id == 4
    tc = "f" if is_f32 else "d"
    sub = 1e-40 if is_f32 else 1e-310
    if waveform == 0:
        return b"\x00" * (total * (4 if is_f32 else 8))
    if waveform == 1:
        val = -0.0 if (seed & 1) else 0.125
        return _pack_array_le(tc, [val] * total)
    if waveform == 10:
        half = n_frames // 2
        return _pack_array_le(tc, ([-0.5] * (half * channels)) + ([0.5] * ((n_frames - half) * channels)))
    if waveform == 11:
        specials = (0.0, -0.0, 1.0, -1.0, 2.5, sub, 1e-20, -1e-20)
        return _pack_array_le(tc, [specials[(i + seed) & 7] for i in range(total)])

    fvals = [0.0] * total
    if waveform == 2:
        inv_n = 2.0 / max(1, n_frames)
        for fr in range(n_frames):
            v = -1.0 + fr * inv_n
            off = fr * channels
            for ch in range(channels):
                fvals[off + ch] = v
    elif waveform == 3:
        imp_fr = seed % max(1, n_frames)
        off = imp_fr * channels
        for ch in range(channels):
            fvals[off + ch] = 1.5 if (ch & 1) == 0 else -1.5
    elif waveform == 4:
        st0 = max(1, int(round(0.013 * _SINE_LUT_SIZE)))
        st1 = max(1, int(round(0.047 * _SINE_LUT_SIZE)))
        for fr in range(n_frames):
            s = 0.7 * lut[(fr * st0) & mask] + 0.25 * lut[(fr * st1) & mask]
            off = fr * channels
            for ch in range(channels):
                fvals[off + ch] = s if (ch & 1) == 0 else -s
    elif waveform == 5:
        k = _SINE_LUT_SIZE / (2.0 * math.pi)
        for fr in range(n_frames):
            s = lut[int((0.02 * fr + 0.0003 * fr * fr) * k) & mask]
            off = fr * channels
            for ch in range(channels):
                fvals[off + ch] = s
    elif waveform == 6:
        inv = 1.0 / 2147483648.0
        for i in range(total):
            fvals[i] = next_u32() * inv - 1.0
    elif waveform == 7:
        prev_f = [0.0] * channels
        inv = 1.0 / 2147483648.0
        for fr in range(n_frames):
            off = fr * channels
            for ch in range(channels):
                n = next_u32() * inv - 1.0
                v = 0.8 * prev_f[ch] + 0.2 * n
                prev_f[ch] = v
                fvals[off + ch] = v
    elif waveform == 8:
        for fr in range(n_frames):
            v = 1.8 if ((fr & 3) < 2) else -1.8
            off = fr * channels
            for ch in range(channels):
                fvals[off + ch] = v
    else:  # waveform == 9
        for i in range(total):
            r = next_u32()
            if (r & 15) == 0:
                fvals[i] = sub
            elif (r & 7) == 0:
                fvals[i] = -0.0
    return _pack_array_le(tc, fvals)


def generate_case(idx: int, seed: int) -> dict:
    h = _mix64(idx * 0xD1B54A32D192ED03 + seed * 0x94D049BB133111EB)
    waveform = int((h >> 24) % 12)
    write_seek = bool((h >> 32) & 1)
    write_md5 = bool((h >> 33) & 1)
    adaptive = bool((h >> 34) & 1)
    with_tags = ((idx % 17) == 0)

    if idx < MC_MF_COUNT:
        preset_idx = idx % len(ALL_PRESETS)
        slot = idx // len(ALL_PRESETS)
        preset_label, preset_int, extra_search, max_comp = ALL_PRESETS[preset_idx]
        fmt_id = FORMAT_IDS[(slot + preset_idx) % len(FORMAT_IDS)]
        channels = MC_CHANNELS_TABLE[(h >> 8) % len(MC_CHANNELS_TABLE)]
        if preset_int <= 2:
            sample_rate = STD_SRS[(h >> 16) % len(STD_SRS)]
            delta = MF_DELTAS_STD[(h >> 40) % len(MF_DELTAS_STD)]
        elif (slot % 40) == 0:
            # ~2.5% (13/preset) exercise full 44.1/48 kHz 32k/49k-sample frames on high presets.
            sample_rate = AUDIO_SRS[(h >> 16) % len(AUDIO_SRS)]
            delta = MF_DELTAS_LONG[(h >> 40) % len(MF_DELTAS_LONG)]
        else:
            sample_rate = LOW_HIGH_SRS[(h >> 16) % len(LOW_HIGH_SRS)]
            delta = MF_DELTAS_STD[(h >> 40) % len(MF_DELTAS_STD)]
        base = base_frame_samples_for(preset_int, max_comp, sample_rate, fmt_id)
        n_frames = base + delta
    else:
        preset_label, preset_int, extra_search, max_comp = PRESET_SCHEDULE[idx % len(PRESET_SCHEDULE)]
        fmt_id = FORMAT_IDS[idx % len(FORMAT_IDS)]
        channels = CHANNELS_TABLE[(h >> 8) % len(CHANNELS_TABLE)]
        sample_rate = SAMPLE_RATES[(h >> 16) % len(SAMPLE_RATES)]
        n_frames = EDGE_LENGTHS[(h >> 40) % len(EDGE_LENGTHS)]

    pcm = _make_pcm(fmt_id, channels, n_frames, waveform, int(h & 0xFFFFFFFF))
    tags = [("ARTIST", f"gen_{idx % 5}"), ("TITLE", f"case_{idx}")] if with_tags else []
    return {
        "idx": idx,
        "preset_label": preset_label,
        "preset_int": preset_int,
        "extra_search": extra_search,
        "max_compression": max_comp,
        "fmt_id": fmt_id,
        "channels": channels,
        "sample_rate": sample_rate,
        "n_frames": n_frames,
        "write_seek_table": write_seek,
        "write_md5": write_md5,
        "enable_adaptive_frames": adaptive,
        "tags": tags,
        "pcm": pcm,
    }


def _worker_encode_range(
    args: tuple[int, int, int, str, bool]
) -> list[tuple[int, str, int, int, int, int, int, int, str]]:
    start_idx, end_idx, seed, lib_path, verify_decode = args
    if str(PY_BINDINGS) not in sys.path:
        sys.path.insert(0, str(PY_BINDINGS))
    import takx

    out: list[tuple[int, str, int, int, int, int, int, int, str]] = []
    for idx in range(start_idx, end_idx):
        c = generate_case(idx, seed)
        buf = io.BytesIO()
        with takx.Encoder(
            buf,
            sample_format=takx.SampleFormat(c["fmt_id"]),
            channels=c["channels"],
            sample_rate=c["sample_rate"],
            total_samples=c["n_frames"],
            preset=c["preset_int"],
            extra_search=c["extra_search"],
            max_compression=c["max_compression"],
            threads=1,
            write_seek_table=c["write_seek_table"],
            write_md5=c["write_md5"],
            enable_adaptive_frames=c["enable_adaptive_frames"],
            seekable=True,
            library_path=lib_path,
        ) as enc:
            for k, v in c["tags"]:
                enc.add_tag(k, v)
            enc.write_frames(c["pcm"])
        encoded = buf.getvalue()
        encoded_frames = read_takx_footer_total_frames(encoded)
        sha = hashlib.sha256(encoded).hexdigest()
        if verify_decode:
            dec_info, dec_pcm = _decode_bytes(takx, encoded, c["write_md5"], lib_path)
            if dec_pcm != c["pcm"]:
                raise RuntimeError(
                    f"Candidate bit-exact decode FAILED at idx={idx} "
                    f"({c['preset_label']}, {FORMAT_NAMES[c['fmt_id']]}, ch={c['channels']}, n={c['n_frames']})"
                )
            if int(dec_info.total_frames) != encoded_frames:
                raise RuntimeError(
                    f"Footer total_frames mismatch at idx={idx}: footer={encoded_frames} vs decoder={dec_info.total_frames}"
                )
        out.append((
            idx,
            c["preset_label"],
            c["fmt_id"],
            c["channels"],
            c["sample_rate"],
            c["n_frames"],
            encoded_frames,
            len(encoded),
            sha,
        ))
    return out


def _decode_bytes(takx_mod: object, data: bytes, verify_md5: bool, lib_path: str) -> tuple[object, bytes]:
    with takx_mod.Decoder(io.BytesIO(data), verify_md5=verify_md5, library_path=lib_path) as dec:
        return dec.info, dec.read_all()


def _run_isolated_pool(
    count: int,
    seed: int,
    lib_path: str,
    workers: int,
    verify_decode: bool,
) -> list[tuple[int, str, int, int, int, int, int, int, str]]:
    ctx = multiprocessing.get_context("spawn")
    chunk = max(1, min(128, (count + workers * 8 - 1) // (workers * 8)))
    tasks = [
        (s, min(count, s + chunk), seed, lib_path, verify_decode)
        for s in range(0, count, chunk)
    ]
    results: list[tuple[int, str, int, int, int, int, int, int, str]] = []
    done = 0
    step = max(1, count // 5)
    next_mark = step
    t0 = time.monotonic()
    with ctx.Pool(processes=workers) as pool:
        for part in pool.imap_unordered(_worker_encode_range, tasks):
            results.extend(part)
            done += len(part)
            if done >= next_mark or done == count:
                print(f"[gen_cmp]   {done}/{count} ({time.monotonic() - t0:.1f}s)", flush=True)
                while next_mark <= done:
                    next_mark += step
    results.sort(key=lambda r: r[0])
    return results


def compare_results(
    base_res: list[tuple[int, str, int, int, int, int, int, int, str]],
    cand_res: list[tuple[int, str, int, int, int, int, int, int, str]],
    allowed: dict[tuple[str, str], set[str]],
    *,
    min_count: int = 0,
    min_mc_mf_per_preset: int = 500,
) -> dict:
    if len(base_res) != len(cand_res):
        raise RuntimeError(f"Result count mismatch: baseline={len(base_res)} vs candidate={len(cand_res)}")
    count = len(base_res)
    diffs: list[dict] = []
    listed_diffs: list[dict] = []
    unlisted_diffs: list[dict] = []
    presets_seen: set[str] = set()
    formats_seen: set[str] = set()
    mc_mf_by_preset: dict[str, int] = {p: 0 for p in ALL_PRESET_LABELS}

    for b, c in zip(base_res, cand_res):
        idx, preset_label, fmt_id, ch, sr, n_fr, b_enc_fr, b_len, b_sha = b
        c_idx, _, _, _, _, _, c_enc_fr, c_len, c_sha = c
        assert idx == c_idx
        presets_seen.add(preset_label)
        formats_seen.add(FORMAT_NAMES[fmt_id])
        if ch >= 2 and min(b_enc_fr, c_enc_fr) >= 2 and preset_label in mc_mf_by_preset:
            mc_mf_by_preset[preset_label] += 1
        if b_len == c_len and b_sha == c_sha:
            continue
        allowed_tracks = allowed.get(("takx", preset_label))
        is_listed = bool(allowed_tracks) and ("*" in allowed_tracks)
        rec = {
            "idx": idx,
            "mode": "takx",
            "preset": preset_label,
            "format": FORMAT_NAMES[fmt_id],
            "channels": ch,
            "sample_rate": sr,
            "n_frames": n_fr,
            "baseline_encoded_frames": b_enc_fr,
            "candidate_encoded_frames": c_enc_fr,
            "baseline_bytes": b_len,
            "candidate_bytes": c_len,
            "baseline_sha256": b_sha,
            "candidate_sha256": c_sha,
            "listed_in_changelog": is_listed,
        }
        diffs.append(rec)
        if is_listed:
            listed_diffs.append(rec)
        else:
            unlisted_diffs.append(rec)

    count_ok = count >= min_count
    mc_mf_ok = all(mc_mf_by_preset[p] >= min_mc_mf_per_preset for p in ALL_PRESET_LABELS)
    passed = count_ok and mc_mf_ok and (len(unlisted_diffs) == 0)
    return {
        "count": count,
        "min_count": min_count,
        "count_ok": count_ok,
        "min_mc_mf_per_preset": min_mc_mf_per_preset,
        "mc_mf_ok": mc_mf_ok,
        "multichannel_multiframe_by_preset": mc_mf_by_preset,
        "multichannel_multiframe_total": sum(mc_mf_by_preset.values()),
        "equal_count": count - len(diffs),
        "diff_count": len(diffs),
        "listed_diff_count": len(listed_diffs),
        "unlisted_diff_count": len(unlisted_diffs),
        "presets_tested": sorted(presets_seen),
        "formats_tested": sorted(formats_seen),
        "diffs_sample": diffs[:20],
        "unlisted_diffs_sample": unlisted_diffs[:20],
        "passed": passed,
    }


def run_cli_spot_check(
    base_takc: Path,
    cand_takc: Path,
    allowed: dict[tuple[str, str], set[str]],
) -> dict:
    """Spot-check takc CLI across deterministic WAV fixtures (takx p0..p4m + compat p2/p4m)."""
    total = 0
    unlisted: list[dict] = []
    diffs: list[dict] = []
    with tempfile.TemporaryDirectory(prefix="takx_gen_cli_") as td_s:
        td = Path(td_s)
        for fi, (fmt_id, bps, sfmt, ch, n_fr) in enumerate((
            (1, 16, "pcm", 2, 1024),
            (2, 24, "pcm", 1, 777),
            (4, 32, "float32", 2, 513),
        )):
            pcm = _make_pcm(fmt_id, ch, n_fr, 4 + fi, 9000 + fi)
            wav_p = td / f"spot_{fi}.wav"
            wav_p.write_bytes(canonical_wav_bytes(pcm, 44100, ch, bps, sample_format=sfmt))
            presets_to_run: list[tuple[str, str]] = [
                ("takx", p) for p in ALL_PRESET_LABELS
            ]
            if sfmt == "pcm":
                presets_to_run.extend([("compat", "p2"), ("compat", "p4m")])
            for mode, pr in presets_to_run:
                ext = ".takx" if mode == "takx" else ".tak"
                bo = td / f"b_{fi}_{mode}_{pr}{ext}"
                co = td / f"c_{fi}_{mode}_{pr}{ext}"
                b_flag = "-x" if mode == "takx" else "-tak"
                extra = [] if mode == "takx" else ["-md5"]
                subprocess.run(
                    [str(base_takc), "-e", b_flag, f"-{pr}", *extra, "-overwrite", "-q", str(wav_p), str(bo)],
                    check=True,
                )
                subprocess.run(
                    [str(cand_takc), "-e", b_flag, f"-{pr}", *extra, "-overwrite", "-q", str(wav_p), str(co)],
                    check=True,
                )
                bs, cs = bo.stat().st_size, co.stat().st_size
                bh, chs = sha256_file(bo), sha256_file(co)
                total += 1
                if bs != cs or bh != chs:
                    tr = allowed.get((mode, pr))
                    is_listed = bool(tr) and ("*" in tr)
                    rec = {
                        "fixture": wav_p.name,
                        "mode": mode,
                        "preset": pr,
                        "baseline_bytes": bs,
                        "candidate_bytes": cs,
                        "baseline_sha256": bh,
                        "candidate_sha256": chs,
                        "listed_in_changelog": is_listed,
                    }
                    diffs.append(rec)
                    if not is_listed:
                        unlisted.append(rec)
                bo.unlink(missing_ok=True)
                co.unlink(missing_ok=True)
    return {
        "total": total,
        "equal": total - len(diffs),
        "diff_count": len(diffs),
        "unlisted_diff_count": len(unlisted),
        "diffs": diffs,
        "passed": len(unlisted) == 0,
    }


def render_summary_markdown(doc: dict) -> str:
    cli = doc.get("cli_spot_check")
    cli_line = (
        f"`{cli['equal']}/{cli['total']}` equal (`unlisted={cli['unlisted_diff_count']}`)"
        if cli
        else "skipped"
    )
    mc_mf = doc.get("multichannel_multiframe_by_preset") or {}
    mc_mf_s = ", ".join(f"{k}={mc_mf.get(k, 0)}" for k in ALL_PRESET_LABELS)
    lines = [
        "## Generated-Input Byte-Exact Comparison",
        "",
        f"- **Baseline:** `{doc['baseline_label']}` (`{doc['baseline_lib_sha256'][:12]}...`)",
        f"- **Candidate:** `{doc['candidate_lib_sha256'][:12]}...`",
        f"- **Library Pairs:** `{doc['equal_count']}/{doc['count']}` equal (min `{doc['min_count']}`, `diffs={doc['diff_count']}`, `listed={doc['listed_diff_count']}`, `unlisted={doc['unlisted_diff_count']}`)",
        f"- **Multi-Ch (>=2) Multi-Frame (>=2) / Preset (floor `{doc.get('min_mc_mf_per_preset', 0)}`):** `{mc_mf_s}` (total `{doc.get('multichannel_multiframe_total', 0)}`, ok=`{doc.get('mc_mf_ok', False)}`)",
        f"- **CLI Spot-Check:** {cli_line}",
        f"- **Presets:** `{', '.join(doc['presets_tested'])}`",
        f"- **Formats:** `{', '.join(doc['formats_tested'])}`",
        f"- **Result:** `{'PASS' if doc['passed'] else 'FAIL'}`",
    ]
    sample = doc.get("unlisted_diffs_sample") or []
    if sample:
        lines.extend([
            "",
            "### Unlisted Differences (first 20)",
            "",
            "| Idx | Preset | Format | Ch | Frames | Baseline (B) | Candidate (B) | Baseline SHA-256 | Candidate SHA-256 |",
            "| ---: | :--- | :--- | ---: | ---: | ---: | ---: | :--- | :--- |",
        ])
        for d in sample:
            lines.append(
                f"| `{d['idx']}` | `-{d['preset']}` | `{d['format']}` | `{d['channels']}` | `{d['n_frames']}` | "
                f"`{d['baseline_bytes']:,}` | `{d['candidate_bytes']:,}` | "
                f"`{d['baseline_sha256']}` | `{d['candidate_sha256']}` |"
            )
    return "\n".join(lines)


def _make_synthetic_footer(total_samples: int, total_frames: int) -> bytes:
    buf = bytearray(TAKX_FOOTER_SIZE)
    buf[0] = TAKX_FOOTER_TYPE
    struct.pack_into("<QQQ", buf, 1, total_samples, total_frames, 0)
    buf[-4:] = TAKX_FOOTER_MAGIC
    return bytes(buf)


def run_self_test() -> int:
    passed = 0
    failed = 0

    def check(name: str, cond: bool, detail: str = "") -> None:
        nonlocal passed, failed
        if cond:
            passed += 1
            print(f"  [PASS] {name}: {detail}")
        else:
            failed += 1
            print(f"  [FAIL] {name}: {detail}", file=sys.stderr)

    # 1. Determinism & coverage across first 120 cases
    c1 = generate_case(17, 20261222)
    c2 = generate_case(17, 20261222)
    check("generator_deterministic", c1 == c2 and len(c1["pcm"]) > 0, f"len={len(c1['pcm'])}")

    fmts = set()
    presets = set()
    for i in range(200):
        ci = generate_case(i, 20261222)
        fmts.add(FORMAT_NAMES[ci["fmt_id"]])
        presets.add(ci["preset_label"])
    check(
        "generator_covers_all_formats_and_presets",
        len(fmts) == 6 and presets == set(ALL_PRESET_LABELS),
        f"fmts={sorted(fmts)} presets={sorted(presets)}",
    )

    # 2. Schedule guarantees >= 500 multi-channel multi-frame inputs per preset
    # (check geometry without allocating PCM buffers by mirroring generate_case logic)
    mc_mf_sched: dict[str, int] = {p: 0 for p in ALL_PRESET_LABELS}
    high_sr_sched: dict[str, int] = {p: 0 for p in ("p3", "p4", "p4m")}
    for idx in range(MC_MF_COUNT):
        h = _mix64(idx * 0xD1B54A32D192ED03 + 20261222 * 0x94D049BB133111EB)
        preset_idx = idx % len(ALL_PRESETS)
        slot = idx // len(ALL_PRESETS)
        pl, pi, _es, mc = ALL_PRESETS[preset_idx]
        fid = FORMAT_IDS[(slot + preset_idx) % len(FORMAT_IDS)]
        ch = MC_CHANNELS_TABLE[(h >> 8) % len(MC_CHANNELS_TABLE)]
        if pi <= 2:
            sr = STD_SRS[(h >> 16) % len(STD_SRS)]
            delta = MF_DELTAS_STD[(h >> 40) % len(MF_DELTAS_STD)]
        elif (slot % 40) == 0:
            sr = AUDIO_SRS[(h >> 16) % len(AUDIO_SRS)]
            delta = MF_DELTAS_LONG[(h >> 40) % len(MF_DELTAS_LONG)]
        else:
            sr = LOW_HIGH_SRS[(h >> 16) % len(LOW_HIGH_SRS)]
            delta = MF_DELTAS_STD[(h >> 40) % len(MF_DELTAS_STD)]
        base = base_frame_samples_for(pi, mc, sr, fid)
        if ch >= 2 and base + delta > base:
            mc_mf_sched[pl] += 1
            if pl in high_sr_sched and sr >= 44100:
                high_sr_sched[pl] += 1
    check(
        "schedule_500_mc_mf_per_preset",
        all(mc_mf_sched[p] >= 500 for p in ALL_PRESET_LABELS) and all(v >= 12 for v in high_sr_sched.values()),
        f"mc_mf={mc_mf_sched} high_sr={high_sr_sched}",
    )

    # 3. Footer parser extracts exact total_frames and rejects malformed footers
    good_stream = b"TKX2" + b"\x00" * 10 + _make_synthetic_footer(16385, 3)
    bad_magic = bytearray(good_stream)
    bad_magic[-1] = ord("Z")
    bad_type = bytearray(good_stream)
    bad_type[-TAKX_FOOTER_SIZE] = 0x01
    bad_ok = True
    for bad in (b"short", bytes(bad_magic), bytes(bad_type)):
        try:
            read_takx_footer_total_frames(bad)
            bad_ok = False
        except ValueError:
            pass
    check("footer_total_frames_parser", read_takx_footer_total_frames(good_stream) == 3 and bad_ok, "valid=3 bad_rejected=True")

    # 4. Verify extra_search=True case is labeled p2e and not authorized by takx/-p2
    allowed_only_p2 = parse_changelog_byte_changes("## [2.13.0]\n- Byte change: `takx/-p2` (`all`)\n", "2.13.0")
    p2e_base = [(0, "p2e", 1, 2, 44100, 64, 1, 240, "a" * 64)]
    p2e_cand = [(0, "p2e", 1, 2, 44100, 64, 1, 240, "b" * 64)]
    r_p2e_blocked = compare_results(p2e_base, p2e_cand, allowed_only_p2, min_count=1, min_mc_mf_per_preset=0)
    allowed_p2e = parse_changelog_byte_changes("## [2.13.0]\n- Byte change: `takx/-p2e` (`all`)\n", "2.13.0")
    r_p2e_ok = compare_results(p2e_base, p2e_cand, allowed_p2e, min_count=1, min_mc_mf_per_preset=0)
    check(
        "p2e_distinct_from_p2_allowlist",
        (r_p2e_blocked["passed"] is False) and (r_p2e_blocked["unlisted_diff_count"] == 1) and (r_p2e_ok["passed"] is True),
        f"p2_blocks_p2e={not r_p2e_blocked['passed']} p2e_allows_p2e={r_p2e_ok['passed']}",
    )

    sha_a = "a" * 64
    sha_b = "b" * 64
    base_rows = [
        (0, "p0", 0, 1, 44100, 64, 1, 120, sha_a),
        (1, "p2", 1, 2, 44100, 64, 1, 240, sha_a),
    ]
    # 5. Equal pass (when floor=0)
    r_eq = compare_results(base_rows, list(base_rows), {}, min_count=2, min_mc_mf_per_preset=0)
    check("equal_pairs_pass", r_eq["passed"] is True and r_eq["diff_count"] == 0, f"passed={r_eq['passed']}")

    # 6. 1-byte equal-length diff with empty changelog fails
    cand_diff = [
        (0, "p0", 0, 1, 44100, 64, 1, 120, sha_b),
        (1, "p2", 1, 2, 44100, 64, 1, 240, sha_a),
    ]
    r_fail = compare_results(base_rows, cand_diff, {}, min_count=2, min_mc_mf_per_preset=0)
    check(
        "equal_len_1byte_diff_rejected",
        r_fail["passed"] is False and r_fail["unlisted_diff_count"] == 1,
        f"unlisted={r_fail['unlisted_diff_count']}",
    )

    # 7. Unlisted preset still fails when another preset is listed
    allowed_p2 = parse_changelog_byte_changes("## [2.13.0]\n- Byte change: `takx/-p2` (`all`)\n", "2.13.0")
    r_wrong = compare_results(base_rows, cand_diff, allowed_p2, min_count=2, min_mc_mf_per_preset=0)
    check("unlisted_preset_rejected_with_other_listed", r_wrong["passed"] is False, f"unlisted={r_wrong['unlisted_diff_count']}")

    # 8. Listed preset passes while unlisted still fails
    cand_both = [
        (0, "p0", 0, 1, 44100, 64, 1, 120, sha_b),
        (1, "p2", 1, 2, 44100, 64, 1, 240, sha_b),
    ]
    r_mixed = compare_results(base_rows, cand_both, allowed_p2, min_count=2, min_mc_mf_per_preset=0)
    check(
        "listed_allowed_unlisted_rejected",
        r_mixed["passed"] is False and r_mixed["listed_diff_count"] == 1 and r_mixed["unlisted_diff_count"] == 1,
        f"listed={r_mixed['listed_diff_count']} unlisted={r_mixed['unlisted_diff_count']}",
    )

    # 9. count < min_count fails
    r_low = compare_results(base_rows, list(base_rows), {}, min_count=3, min_mc_mf_per_preset=0)
    check("below_min_count_rejected", r_low["passed"] is False and r_low["count_ok"] is False, f"count={r_low['count']} < 3")

    # 10. Multi-channel multi-frame floor rejects 499/500, mono, and single-frame; accepts 500/500
    full_rows: list[tuple[int, str, int, int, int, int, int, int, str]] = []
    ri = 0
    for pl in ALL_PRESET_LABELS:
        for _ in range(500):
            full_rows.append((ri, pl, 1, 2, 16000, 8193, 2, 1000, sha_a))
            ri += 1
    r_mc_ok = compare_results(full_rows, list(full_rows), {}, min_count=3500, min_mc_mf_per_preset=500)
    rows_499 = list(full_rows[:-1]) + [(ri - 1, "p4m", 1, 1, 16000, 8193, 2, 1000, sha_a)]
    r_mc_mono = compare_results(rows_499, list(rows_499), {}, min_count=3500, min_mc_mf_per_preset=500)
    rows_1fr = list(full_rows[:-1]) + [(ri - 1, "p4m", 1, 2, 16000, 8193, 1, 1000, sha_a)]
    r_mc_1fr = compare_results(rows_1fr, list(rows_1fr), {}, min_count=3500, min_mc_mf_per_preset=500)
    check(
        "mc_mf_floor_500_enforced",
        (r_mc_ok["passed"] is True and r_mc_ok["mc_mf_ok"] is True)
        and (r_mc_mono["passed"] is False and r_mc_mono["mc_mf_ok"] is False)
        and (r_mc_1fr["passed"] is False and r_mc_1fr["mc_mf_ok"] is False),
        f"ok={r_mc_ok['mc_mf_ok']} mono_rejected={not r_mc_mono['mc_mf_ok']} 1fr_rejected={not r_mc_1fr['mc_mf_ok']}",
    )

    print(f"SUMMARY [compare_generated_bytes_self_test]: PASS={passed}, FAIL={failed}, TOTAL={passed + failed}")
    return 0 if failed == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser(description="Compare encoded bytes across N generated inputs vs previous release.")
    ap.add_argument("--baseline-lib", help="Path to previous release libtakx shared library")
    ap.add_argument("--candidate-lib", help="Path to candidate libtakx shared library")
    ap.add_argument("--baseline-takc", help="Optional path to previous release takc CLI for spot-check")
    ap.add_argument("--candidate-takc", help="Optional path to candidate takc CLI for spot-check")
    ap.add_argument("--baseline-label", default="prev-release", help="Display label for baseline release")
    ap.add_argument("--count", type=int, default=10000, help="Number of generated inputs to compare")
    ap.add_argument("--min-count", type=int, default=10000, help="Minimum required input count")
    ap.add_argument(
        "--min-mc-mf-per-preset",
        type=int,
        default=500,
        help="Minimum multi-channel (>=2 ch) multi-frame (>=2 encoded frames) outputs required per preset",
    )
    ap.add_argument("--seed", type=int, default=20261222, help="Deterministic generator seed")
    ap.add_argument("--workers", type=int, default=0, help="Worker processes per pool (0 = auto <= 4)")
    ap.add_argument("--changelog", default="", help="Path to CHANGELOG.md for structured byte-change declarations")
    ap.add_argument("--current-version", default="", help="Override current version for CHANGELOG lookup")
    ap.add_argument("--json", help="Write summary JSON report to path")
    ap.add_argument("--render-summary", help="Render Markdown summary from JSON report and exit")
    ap.add_argument("--self-test", action="store_true", help="Run self-tests and exit")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    if args.render_summary:
        doc = json.loads(Path(args.render_summary).read_text(encoding="utf-8"))
        print(render_summary_markdown(doc))
        return 0

    if not args.baseline_lib or not args.candidate_lib:
        ap.error("--baseline-lib and --candidate-lib are required")

    base_lib = Path(args.baseline_lib).resolve()
    cand_lib = Path(args.candidate_lib).resolve()
    for p in (base_lib, cand_lib):
        if not p.is_file():
            raise FileNotFoundError(f"Shared library not found: {p}")

    current_version = args.current_version or read_version_string(ROOT)
    allowed: dict[tuple[str, str], set[str]] = {}
    if args.changelog:
        cl_path = Path(args.changelog)
        if not cl_path.is_file():
            raise FileNotFoundError(f"Changelog not found: {cl_path}")
        allowed = parse_changelog_byte_changes(cl_path.read_text(encoding="utf-8"), current_version)

    workers = args.workers if args.workers > 0 else max(1, min(4, os.cpu_count() or 1))
    print(
        f"[gen_cmp] count={args.count} min_count={args.min_count} min_mc_mf={args.min_mc_mf_per_preset} "
        f"seed={args.seed} workers={workers} baseline={args.baseline_label} version={current_version}",
        flush=True,
    )

    t0 = time.monotonic()
    print("[gen_cmp] running isolated baseline pool...", flush=True)
    base_res = _run_isolated_pool(args.count, args.seed, str(base_lib), workers, verify_decode=False)
    print(f"[gen_cmp] baseline pool complete ({len(base_res)} outputs in {time.monotonic() - t0:.1f}s)", flush=True)

    t1 = time.monotonic()
    print("[gen_cmp] running isolated candidate pool (with bit-exact decode verify)...", flush=True)
    cand_res = _run_isolated_pool(args.count, args.seed, str(cand_lib), workers, verify_decode=True)
    print(f"[gen_cmp] candidate pool complete ({len(cand_res)} outputs in {time.monotonic() - t1:.1f}s)", flush=True)

    report = compare_results(
        base_res,
        cand_res,
        allowed,
        min_count=args.min_count,
        min_mc_mf_per_preset=args.min_mc_mf_per_preset,
    )
    report["baseline_label"] = args.baseline_label
    report["baseline_lib_sha256"] = sha256_file(base_lib)
    report["candidate_lib_sha256"] = sha256_file(cand_lib)
    report["current_version"] = current_version
    report["seed"] = args.seed

    if args.baseline_takc and args.candidate_takc:
        cli_res = run_cli_spot_check(
            Path(args.baseline_takc).resolve(),
            Path(args.candidate_takc).resolve(),
            allowed,
        )
        report["cli_spot_check"] = cli_res
        if not cli_res["passed"]:
            report["passed"] = False

    if args.json:
        out_p = Path(args.json)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8", newline="\n")

    print(
        f"SUMMARY [compare_generated_bytes]: equal={report['equal_count']}/{report['count']} "
        f"mc_mf={report['multichannel_multiframe_by_preset']} mc_mf_ok={report['mc_mf_ok']} "
        f"diffs={report['diff_count']} listed={report['listed_diff_count']} "
        f"unlisted={report['unlisted_diff_count']} passed={report['passed']}",
        flush=True,
    )
    if not report["passed"]:
        if not report["count_ok"]:
            print(f"FAIL [compare_generated_bytes]: count {report['count']} < min_count {report['min_count']}", file=sys.stderr)
        if not report["mc_mf_ok"]:
            low = {
                p: report["multichannel_multiframe_by_preset"][p]
                for p in ALL_PRESET_LABELS
                if report["multichannel_multiframe_by_preset"][p] < args.min_mc_mf_per_preset
            }
            print(
                f"FAIL [compare_generated_bytes]: presets below min_mc_mf_per_preset={args.min_mc_mf_per_preset}: {low}",
                file=sys.stderr,
            )
        for d in report["unlisted_diffs_sample"]:
            print(
                f"  - idx={d['idx']} {d['mode']} -{d['preset']} {d['format']} ch={d['channels']} n={d['n_frames']}: "
                f"last={d['baseline_sha256']} ({d['baseline_bytes']} B) != "
                f"cand={d['candidate_sha256']} ({d['candidate_bytes']} B)",
                file=sys.stderr,
            )
        cli = report.get("cli_spot_check")
        if cli and not cli["passed"]:
            print(f"FAIL [compare_generated_bytes]: CLI spot-check had {cli['unlisted_diff_count']} unlisted diff(s)", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
