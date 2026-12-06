#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Deterministically generate the 7 synthetic WAV fixtures under tests/fixtures/wavs/.

Uses only the Python 3 standard library. Produces exact formats, headers, and
frame counts expected by tests/takdecomp_matrix.sh:
  - loud_st.wav        : 44100 Hz, 2 ch, 16-bit PCM (fmt 16 B), 44100 frames
  - quiet_st.wav       : 44100 Hz, 2 ch, 16-bit PCM (fmt 16 B), 44100 frames
  - my_s16_44_st.wav   : 44100 Hz, 2 ch, 16-bit PCM (fmt 16 B), 88200 frames
  - my_s16_44_mono.wav : 44100 Hz, 1 ch, 16-bit PCM (fmt 16 B), 44100 frames
  - my_s24_44_st.wav   : 44100 Hz, 2 ch, 24-bit PCM (WAVE_FORMAT_EXTENSIBLE 40 B, mask 0x3), 30000 frames
  - my_s16_44_6ch.wav  : 44100 Hz, 6 ch, 16-bit PCM (WAVE_FORMAT_EXTENSIBLE 40 B, mask 0x3f), 9000 frames
  - my_s16_8k_mono.wav :  8000 Hz, 1 ch, 16-bit PCM (fmt 16 B),  9000 frames

Usage:
    python tests/generate_fixture_wavs.py          # write tests/fixtures/wavs/*.wav
    python tests/generate_fixture_wavs.py --check  # verify files match generator output
"""

from __future__ import annotations

import argparse
import array
import math
import random
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT_DIR = ROOT / "tests" / "fixtures" / "wavs"
PCM_GUID = b"\x01\x00\x00\x00\x00\x00\x10\x00\x80\x00\x00\xAA\x00\x38\x9B\x71"


def build_wav_bytes(
    pcm: bytes,
    sr: int,
    channels: int,
    bps: int,
    extensible: bool = False,
    channel_mask: int = 0,
) -> bytes:
    block_align = channels * (bps // 8)
    byte_rate = sr * block_align
    if extensible:
        fmt_body = struct.pack(
            "<HHIIHHHHI",
            0xFFFE,
            channels,
            sr,
            byte_rate,
            block_align,
            bps,
            22,
            bps,
            channel_mask,
        ) + PCM_GUID
    else:
        fmt_body = struct.pack("<HHIIHH", 1, channels, sr, byte_rate, block_align, bps)
    pad = b"\x00" if (len(pcm) & 1) else b""
    riff_size = 4 + (8 + len(fmt_body)) + (8 + len(pcm) + len(pad))
    return (
        struct.pack("<4sI4s", b"RIFF", riff_size, b"WAVE")
        + struct.pack("<4sI", b"fmt ", len(fmt_body))
        + fmt_body
        + struct.pack("<4sI", b"data", len(pcm))
        + pcm
        + pad
    )


def pack_i16(samples: list[int]) -> bytes:
    arr = array.array("h", samples)
    if sys.byteorder != "little":
        arr.byteswap()
    return arr.tobytes()


def clamp(v: int, lo: int, hi: int) -> int:
    return lo if v < lo else (hi if v > hi else v)


def gen_stereo_sine(sr: int, n: int, amp: float, phase_r: float) -> bytes:
    two_pi = 2.0 * math.pi
    out = [0] * (n * 2)
    for i in range(n):
        t = two_pi * 440.0 * i / sr
        out[2 * i] = clamp(int(round(amp * math.sin(t))), -32768, 32767)
        out[2 * i + 1] = clamp(int(round(amp * math.sin(t + phase_r))), -32768, 32767)
    return build_wav_bytes(pack_i16(out), sr, 2, 16)


def gen_complex_s16_stereo(sr: int, n: int, seed: int) -> bytes:
    rng = random.Random(seed)
    two_pi = 2.0 * math.pi
    out = [0] * (n * 2)
    for i in range(n):
        t = two_pi * i / sr
        env = 0.65 + 0.35 * math.sin(two_pi * 1.5 * i / sr)
        base = (
            0.40 * math.sin(220.0 * t)
            + 0.25 * math.sin(440.0 * t + 0.4)
            + 0.14 * math.sin(880.0 * t + 1.1)
            + 0.08 * math.sin(1760.0 * t)
        ) * env
        side = 0.12 * math.sin(330.0 * t + 0.7) * env
        nl = 0.04 * rng.uniform(-1.0, 1.0)
        nr = 0.04 * rng.uniform(-1.0, 1.0)
        out[2 * i] = clamp(int(round((base + side + nl) * 28000.0)), -32768, 32767)
        out[2 * i + 1] = clamp(int(round((0.92 * base - side + nr) * 28000.0)), -32768, 32767)
    return build_wav_bytes(pack_i16(out), sr, 2, 16)


def gen_complex_s16_mono(sr: int, n: int, seed: int) -> bytes:
    rng = random.Random(seed)
    two_pi = 2.0 * math.pi
    out = [0] * n
    f0 = 180.0 if sr >= 16000 else 300.0
    for i in range(n):
        t = two_pi * i / sr
        env = 0.60 + 0.40 * math.cos(two_pi * 2.0 * i / sr)
        s = (
            0.45 * math.sin(f0 * t)
            + 0.25 * math.sin(2.0 * f0 * t + 0.3)
            + 0.15 * math.sin(3.0 * f0 * t + 0.9)
        ) * env + 0.05 * rng.uniform(-1.0, 1.0)
        out[i] = clamp(int(round(s * 26000.0)), -32768, 32767)
    return build_wav_bytes(pack_i16(out), sr, 1, 16)


def gen_complex_s24_stereo(sr: int, n: int, seed: int) -> bytes:
    rng = random.Random(seed)
    two_pi = 2.0 * math.pi
    raw = bytearray(n * 6)
    scale = 7000000.0
    for i in range(n):
        t = two_pi * i / sr
        env = 0.70 + 0.30 * math.sin(two_pi * 2.2 * i / sr)
        base = (
            0.42 * math.sin(196.0 * t)
            + 0.24 * math.sin(392.0 * t + 0.5)
            + 0.12 * math.sin(784.0 * t + 1.3)
        ) * env
        side = 0.10 * math.sin(293.66 * t) * env
        lv = clamp(int(round((base + side + 0.02 * rng.uniform(-1.0, 1.0)) * scale)), -8388608, 8388607)
        rv = clamp(int(round((0.90 * base - side + 0.02 * rng.uniform(-1.0, 1.0)) * scale)), -8388608, 8388607)
        raw[i * 6 : i * 6 + 3] = (lv & 0xFFFFFF).to_bytes(3, "little")
        raw[i * 6 + 3 : i * 6 + 6] = (rv & 0xFFFFFF).to_bytes(3, "little")
    return build_wav_bytes(bytes(raw), sr, 2, 24, extensible=True, channel_mask=0x3)


def gen_complex_s16_6ch(sr: int, n: int, seed: int) -> bytes:
    rng = random.Random(seed)
    two_pi = 2.0 * math.pi
    out = [0] * (n * 6)
    freqs = (220.0, 220.0, 330.0, 82.41, 440.0, 440.0)
    phases = (0.0, 0.25, 0.5, 0.1, 0.8, 1.1)
    for i in range(n):
        t = two_pi * i / sr
        common = 0.35 * math.sin(261.63 * t) + 0.18 * math.sin(523.25 * t + 0.4)
        for c in range(6):
            ch_sig = (
                0.55 * common
                + 0.30 * math.sin(freqs[c] * t + phases[c])
                + 0.03 * rng.uniform(-1.0, 1.0)
            )
            out[i * 6 + c] = clamp(int(round(ch_sig * 26000.0)), -32768, 32767)
    return build_wav_bytes(pack_i16(out), sr, 6, 16, extensible=True, channel_mask=0x3F)


def generate_all() -> dict[str, bytes]:
    return {
        "loud_st.wav": gen_stereo_sine(44100, 44100, 29999.0, 0.208),
        "quiet_st.wav": gen_stereo_sine(44100, 44100, 899.0, 0.208),
        "my_s16_44_st.wav": gen_complex_s16_stereo(44100, 88200, seed=202612061),
        "my_s16_44_mono.wav": gen_complex_s16_mono(44100, 44100, seed=202612062),
        "my_s24_44_st.wav": gen_complex_s24_stereo(44100, 30000, seed=202612063),
        "my_s16_44_6ch.wav": gen_complex_s16_6ch(44100, 9000, seed=202612064),
        "my_s16_8k_mono.wav": gen_complex_s16_mono(8000, 9000, seed=202612065),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Generate or verify tests/fixtures/wavs/*.wav")
    ap.add_argument("--check", action="store_true", help="Verify existing files match generator byte-for-byte.")
    args = ap.parse_args()

    fixtures = generate_all()
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    if args.check:
        bad = []
        for name, expected in fixtures.items():
            p = OUT_DIR / name
            if not p.is_file() or p.read_bytes() != expected:
                bad.append(name)
        if bad:
            print(f"Fixture mismatch: {bad}", file=sys.stderr)
            return 1
        print(f"OK: {len(fixtures)}/{len(fixtures)} WAV fixtures match tests/generate_fixture_wavs.py")
        return 0

    for name, data in fixtures.items():
        (OUT_DIR / name).write_bytes(data)
        print(f"Wrote {OUT_DIR / name} ({len(data):,} B)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
