#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Generate deterministic TAK-X conformance vectors and manifest.json.

All source waveforms are synthesized deterministically using only the Python 3
standard library, then encoded with the built `takc` binary to populate
`tests/conformance/vectors/` and `tests/conformance/manifest.json`.

Usage:
    python tests/conformance/generate_vectors.py [--takc build/bin/takc.exe]
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
CONF_DIR = Path(__file__).resolve().parent
VEC_DIR = CONF_DIR / "vectors"
INV_DIR = CONF_DIR / "invalid"
MANIFEST_PATH = CONF_DIR / "manifest.json"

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


def synth_int16_stereo(n: int = 2048, hard_clip: bool = False) -> bytes:
    sr = 44100
    buf = bytearray()
    for i in range(n):
        t = i / sr
        base = 18000.0 * math.sin(2.0 * math.pi * 440.0 * t) + 7000.0 * math.sin(2.0 * math.pi * 1320.0 * t)
        side = 3500.0 * math.cos(2.0 * math.pi * 220.0 * t)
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


def synth_float32_special() -> bytes:
    sr = 48000
    n = 512
    special_l = [
        0x00000000,  # +0.0
        0x80000000,  # -0.0
        0x00000001,  # smallest positive subnormal
        0x80000001,  # smallest negative subnormal
        0x7F800000,  # +Inf
        0xFF800000,  # -Inf
        0x7FC01234,  # quiet NaN with payload
        0x7F805678,  # signaling NaN with payload
        struct.unpack("<I", struct.pack("<f", 2.5))[0],   # > 0 dBFS
        struct.unpack("<I", struct.pack("<f", -3.25))[0], # < -1.0
    ]
    buf = bytearray()
    for i in range(n):
        if i < len(special_l):
            ul = special_l[i]
            ur = special_l[(len(special_l) - 1) - i]
        else:
            t = i / sr
            fl = 0.65 * math.sin(2.0 * math.pi * 660.0 * t)
            fr = 0.60 * math.sin(2.0 * math.pi * 660.0 * t + 0.15)
            ul = struct.unpack("<I", struct.pack("<f", fl))[0]
            ur = struct.unpack("<I", struct.pack("<f", fr))[0]
        buf += struct.pack("<II", ul, ur)
    return build_wav(sr, 2, 32, bytes(buf), is_float=True)


def synth_float64_special() -> bytes:
    sr = 48000
    n = 256
    special = [
        0x0000000000000000,  # +0.0
        0x8000000000000000,  # -0.0
        0x0000000000000001,  # min positive subnormal
        0x8000000000000001,  # min negative subnormal
        0x7FF0000000000000,  # +Inf
        0xFFF0000000000000,  # -Inf
        0x7FF8000012345678,  # quiet NaN payload
        struct.unpack("<Q", struct.pack("<d", 4.125))[0],
    ]
    buf = bytearray()
    for i in range(n):
        if i < len(special):
            u = special[i]
        else:
            t = i / sr
            d = 0.5 * math.sin(2.0 * math.pi * 880.0 * t) + 0.1 * math.cos(2.0 * math.pi * 2640.0 * t)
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
        c3 = 0  # silent LFE channel exercises all_zero channel bit
        c4 = int(round(c0 * 0.6 + 2000.0 * math.cos(2.0 * math.pi * 300.0 * t)))
        c5 = int(round(c1 * 0.6 - 2000.0 * math.cos(2.0 * math.pi * 300.0 * t)))
        buf += struct.pack("<hhhhhh", c0, c1, c2, c3, c4, c5)
    return build_wav(sr, 6, 16, bytes(buf), channel_mask=0x3F)


def resolve_takc(explicit: str | None) -> Path:
    candidates: list[Path] = []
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


def run_takc(takc: Path, args: list[str]) -> None:
    proc = subprocess.run([str(takc), *args], capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError(f"takc failed ({proc.returncode}): {args}\n{proc.stdout}\n{proc.stderr}")


def crc32_ieee(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate TAK-X conformance vectors.")
    parser.add_argument("--takc", help="Path to built takc binary.")
    args = parser.parse_args()
    takc = resolve_takc(args.takc)

    if VEC_DIR.exists():
        shutil.rmtree(VEC_DIR)
    if INV_DIR.exists():
        shutil.rmtree(INV_DIR)
    VEC_DIR.mkdir(parents=True, exist_ok=True)
    INV_DIR.mkdir(parents=True, exist_ok=True)

    valid_specs = [
        ("int8_mono_p0", synth_int8_mono(), ["-e", "-x", "-p0", "-tn1", "-overwrite"], None),
        ("int16_stereo_p2", synth_int16_stereo(2048, False), ["-e", "-x", "-p2", "-tn1", "-overwrite"], None),
        ("int16_stereo_p4m_clip", synth_int16_stereo(2048, True), ["-e", "-x", "-p4m", "-tn1", "-overwrite"], None),
        ("int24_stereo_p3", synth_int24_stereo(), ["-e", "-x", "-p3", "-tn1", "-overwrite"], None),
        ("int32_mono_p1", synth_int32_mono(), ["-e", "-x", "-p1", "-tn1", "-overwrite"], None),
        ("float32_special", synth_float32_special(), ["-e", "-x", "-p2", "-tn1", "-overwrite"], None),
        ("float64_special", synth_float64_special(), ["-e", "-x", "-p2", "-tn1", "-overwrite"], None),
        ("multich_6ch_p2", synth_multich_6ch(), ["-e", "-x", "-p2", "-tn1", "-overwrite"], None),
        ("hybrid_lossy3", synth_int16_stereo(2048, False), ["-e", "-x", "-p2", "-lossy3", "-c", "-tn1", "-overwrite"], "256:1280"),
        ("seek_multiframe_p0", synth_int16_stereo(18000, False), ["-e", "-x", "-p0", "-tn1", "-overwrite"], "4000:12000"),
    ]

    manifest_valid: list[dict[str, object]] = []
    with tempfile.TemporaryDirectory(prefix="takx_conf_gen_") as td:
        tmp = Path(td)
        for name, wav_bytes, enc_flags, seek_spec in valid_specs:
            wav_in = tmp / f"{name}.wav"
            wav_in.write_bytes(wav_bytes)
            takx_out = VEC_DIR / f"{name}.takx"
            run_takc(takc, [*enc_flags, str(wav_in), str(takx_out)])

            is_hybrid = "-c" in enc_flags
            corr_out = VEC_DIR / f"{name}.takxc"

            # Verify decoded output immediately
            dec_wav = tmp / f"{name}_dec.wav"
            run_takc(takc, ["-d", "-overwrite", str(takx_out), str(dec_wav)])
            if dec_wav.read_bytes() != wav_bytes:
                raise RuntimeError(f"Roundtrip WAV mismatch while generating {name}")

            entry: dict[str, object] = {
                "name": name,
                "takx": f"vectors/{name}.takx",
                "takx_sha256": sha256_file(takx_out),
                "takx_bytes": takx_out.stat().st_size,
                "expected_wav_sha256": sha256_bytes(wav_bytes),
                "expected_wav_bytes": len(wav_bytes),
                "hybrid": is_hybrid,
            }

            if is_hybrid:
                if not corr_out.is_file():
                    raise RuntimeError(f"Expected hybrid correction sidecar missing: {corr_out}")
                lossy_wav = tmp / f"{name}_lossy.wav"
                run_takc(takc, ["-d", "-noc", "-overwrite", str(takx_out), str(lossy_wav)])
                entry["takxc"] = f"vectors/{name}.takxc"
                entry["takxc_sha256"] = sha256_file(corr_out)
                entry["takxc_bytes"] = corr_out.stat().st_size
                entry["expected_lossy_wav_sha256"] = sha256_file(lossy_wav)

            if seek_spec:
                seek_wav = tmp / f"{name}_seek.wav"
                run_takc(takc, ["-d", f"--seek={seek_spec}", "-overwrite", str(takx_out), str(seek_wav)])
                s_lo, s_hi = (int(x) for x in seek_spec.split(":"))
                # Extract raw PCM slice from original WAV (44-byte canonical PCM header)
                exp_pcm_slice = wav_bytes[44 + s_lo * 4 : 44 + s_hi * 4]
                got_seek_pcm = seek_wav.read_bytes()[44:]
                if got_seek_pcm != exp_pcm_slice:
                    raise RuntimeError(f"Seek slice mismatch while generating {name}")
                entry["seek_range"] = seek_spec
                entry["expected_seek_pcm_sha256"] = sha256_bytes(exp_pcm_slice)

            manifest_valid.append(entry)

    # Synthesize targeted malformed streams from int16_stereo_p2.takx
    base_bytes = (VEC_DIR / "int16_stereo_p2.takx").read_bytes()
    invalid_cases: list[tuple[str, bytes, str]] = []

    # 1. Bad magic
    b = bytearray(base_bytes)
    b[3] = ord("9")
    invalid_cases.append(("bad_magic", bytes(b), "Invalid stream magic (TKX9 instead of TKX2)"))

    # 2. Corrupted header CRC-32
    b = bytearray(base_bytes)
    b[30] ^= 0x01
    invalid_cases.append(("bad_header_crc", bytes(b), "Header CRC-32 mismatch"))

    # 3. Reserved header flag bit set (with recomputed header CRC so parser reaches flag check)
    b = bytearray(base_bytes)
    b[5] |= 0x80
    b[30:34] = struct.pack("<I", crc32_ieee(bytes(b[:30])))
    invalid_cases.append(("reserved_header_flag", bytes(b), "Reserved header flag bit 7 set with valid CRC"))

    # 4. Corrupted chunk payload byte (breaks chunk CRC-32)
    b = bytearray(base_bytes)
    b[len(b) // 2] ^= 0x40
    invalid_cases.append(("bad_chunk_crc", bytes(b), "Bit flip inside chunk payload breaking chunk CRC-32"))

    # 5. Truncated footer
    invalid_cases.append(("truncated_footer", base_bytes[:-12], "Stream truncated inside 49-byte StreamFooter"))

    # 6. Non-contiguous AudioFrame start_sample (with valid chunk CRC so decoder reaches contiguity check)
    b = bytearray(base_bytes)
    off = 34
    while off < len(b) and b[off] != 0xFF:
        ctype = b[off]
        plen = struct.unpack_from("<Q", b, off + 1)[0]
        if ctype == 0x10:
            struct.pack_into("<Q", b, off + 9, 17)  # non-zero start_sample on first frame
            new_crc = crc32_ieee(bytes(b[off : off + 9 + plen]))
            struct.pack_into("<I", b, off + 9 + plen, new_crc)
            break
        off += 9 + plen + 4
    invalid_cases.append(("non_contiguous_frame", bytes(b), "AudioFrame start_sample != expected_next_sample"))

    manifest_invalid: list[dict[str, object]] = []
    for name, payload, reason in invalid_cases:
        out_p = INV_DIR / f"{name}.takx"
        out_p.write_bytes(payload)
        manifest_invalid.append({
            "name": name,
            "takx": f"invalid/{name}.takx",
            "takx_sha256": sha256_bytes(payload),
            "reason": reason,
        })

    manifest = {
        "format": "TAK-X TKX2 / v2.1",
        "generator": "tests/conformance/generate_vectors.py",
        "valid": manifest_valid,
        "invalid": manifest_invalid,
    }
    MANIFEST_PATH.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"Generated {len(manifest_valid)} valid and {len(manifest_invalid)} invalid conformance vectors.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
