#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Measure TAK-X single-threaded decode speed: NEON/SIMD vs scalar (TAKX_DISABLE_SIMD=1).

Generates deterministic complex stereo 44.1 kHz WAV fixtures (Int16 and Int24),
encodes each once with `takc -e -x -p2`, verifies exact SHA-256 round-trip
fidelity on every decode, and reports the interleaved median of N runs.
Intended primarily for the CI Linux ARM64 (`ubuntu-24.04-arm`) runner.
"""

from __future__ import annotations

import argparse
import hashlib
import math
import os
import platform
import statistics
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            blk = f.read(65536)
            if not blk:
                break
            h.update(blk)
    return h.hexdigest()


def generate_complex_stereo_wav(path: Path, seconds: float, bps: int, sample_rate: int = 44100) -> int:
    """Write a deterministic non-stationary stereo WAV (harmonics + transients + noise)."""
    n_frames = int(round(seconds * sample_rate))
    channels = 2
    block_align = channels * (bps // 8)
    data_bytes = n_frames * block_align

    # 4096-entry sine LUT in [-1.0, 1.0]
    lut = [math.sin((2.0 * math.pi * i) / 4096.0) for i in range(4096)]

    hdr = struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF",
        36 + data_bytes,
        b"WAVE",
        b"fmt ",
        16,
        1,
        channels,
        sample_rate,
        sample_rate * block_align,
        block_align,
        bps,
        b"data",
        data_bytes,
    )

    scale = 32767.0 if bps == 16 else 8388607.0
    max_val = 32767 if bps == 16 else 8388607
    min_val = -32768 if bps == 16 else -8388608
    buf = bytearray(data_bytes)
    rng = 0x243F6A88 if bps == 16 else 0x85A308D3

    p1 = 0
    p2 = 0
    p3 = 0
    p4 = 0
    s1 = 17  # ~183 Hz
    s2 = 41  # ~441 Hz
    s3 = 97  # ~1044 Hz
    s4 = 223  # ~2400 Hz
    off = 0

    for i in range(n_frames):
        rng = (rng * 1664525 + 1013904223) & 0xFFFFFFFF
        noise_l = ((rng >> 16) - 32768) / 32768.0
        rng = (rng * 1664525 + 1013904223) & 0xFFFFFFFF
        noise_r = ((rng >> 16) - 32768) / 32768.0

        # Non-stationary transient envelope every 4096 samples
        phase_blk = i & 4095
        env = 0.25 + (0.70 if phase_blk < 384 else 0.35 * (1.0 - phase_blk / 4096.0))
        if (i & 8191) == 0:
            s1 = 15 + ((i >> 13) % 9)
            s3 = 89 + ((i >> 12) % 21)

        p1 = (p1 + s1) & 4095
        p2 = (p2 + s2) & 4095
        p3 = (p3 + s3) & 4095
        p4 = (p4 + s4) & 4095

        mid = env * (0.45 * lut[p1] + 0.25 * lut[p2] + 0.15 * lut[p3] + 0.08 * lut[p4]) + 0.02 * noise_l
        side = 0.20 * env * (lut[(p2 + 512) & 4095] - 0.5 * lut[(p4 + 1024) & 4095]) + 0.015 * noise_r
        lf = mid + side
        rf = mid - side

        li = int(round(lf * scale))
        ri = int(round(rf * scale))
        if li < min_val:
            li = min_val
        elif li > max_val:
            li = max_val
        if ri < min_val:
            ri = min_val
        elif ri > max_val:
            ri = max_val

        if bps == 16:
            struct.pack_into("<hh", buf, off, li, ri)
            off += 4
        else:
            ul = li & 0xFFFFFF
            ur = ri & 0xFFFFFF
            buf[off + 0] = ul & 0xFF
            buf[off + 1] = (ul >> 8) & 0xFF
            buf[off + 2] = (ul >> 16) & 0xFF
            buf[off + 3] = ur & 0xFF
            buf[off + 4] = (ur >> 8) & 0xFF
            buf[off + 5] = (ur >> 16) & 0xFF
            off += 6

    with path.open("wb") as f:
        f.write(hdr)
        f.write(buf)
    return data_bytes


def run_decode_once(takc: Path, takx_path: Path, out_wav: Path, disable_simd: bool) -> float:
    env = os.environ.copy()
    if disable_simd:
        env["TAKX_DISABLE_SIMD"] = "1"
    else:
        env.pop("TAKX_DISABLE_SIMD", None)
    t0 = time.perf_counter()
    proc = subprocess.run(
        [str(takc), "-d", "-tn1", "-overwrite", "-q", str(takx_path), str(out_wav)],
        env=env,
        capture_output=True,
        text=True,
    )
    t1 = time.perf_counter()
    if proc.returncode != 0:
        raise RuntimeError(
            f"Decode failed (disable_simd={disable_simd}, rc={proc.returncode}): {proc.stdout}\n{proc.stderr}"
        )
    return t1 - t0


def bench_case(takc: Path, workdir: Path, name: str, seconds: float, bps: int, runs: int) -> None:
    wav_path = workdir / name
    takx_path = workdir / (name + ".takx")
    dec_scalar = workdir / (name + ".scalar.wav")
    dec_simd = workdir / (name + ".simd.wav")

    data_bytes = generate_complex_stereo_wav(wav_path, seconds, bps)
    orig_sha = sha256_file(wav_path)
    wav_bytes = wav_path.stat().st_size

    enc = subprocess.run(
        [str(takc), "-e", "-x", "-p2", "-tn0", "-overwrite", "-q", str(wav_path), str(takx_path)],
        capture_output=True,
        text=True,
    )
    if enc.returncode != 0:
        raise RuntimeError(f"Encode failed for {name}: {enc.stdout}\n{enc.stderr}")
    takx_bytes = takx_path.stat().st_size
    ratio_pct = 100.0 * takx_bytes / data_bytes

    # Warmup (1x scalar, 1x SIMD)
    run_decode_once(takc, takx_path, dec_scalar, disable_simd=True)
    if sha256_file(dec_scalar) != orig_sha:
        raise AssertionError(f"{name}: warmup scalar decode SHA-256 mismatch!")
    run_decode_once(takc, takx_path, dec_simd, disable_simd=False)
    if sha256_file(dec_simd) != orig_sha:
        raise AssertionError(f"{name}: warmup SIMD decode SHA-256 mismatch!")

    scalar_times: list[float] = []
    simd_times: list[float] = []
    for _ in range(runs):
        ts = run_decode_once(takc, takx_path, dec_scalar, disable_simd=True)
        if sha256_file(dec_scalar) != orig_sha:
            raise AssertionError(f"{name}: scalar decode SHA-256 mismatch!")
        scalar_times.append(ts)

        tn = run_decode_once(takc, takx_path, dec_simd, disable_simd=False)
        if sha256_file(dec_simd) != orig_sha:
            raise AssertionError(f"{name}: SIMD decode SHA-256 mismatch!")
        simd_times.append(tn)

    med_s = statistics.median(scalar_times)
    med_n = statistics.median(simd_times)
    rt_s = seconds / med_s if med_s > 0.0 else 0.0
    rt_n = seconds / med_n if med_n > 0.0 else 0.0
    speedup = med_s / med_n if med_n > 0.0 else 0.0

    print(
        f"Case: {name} ({seconds:.1f}s, {bps}-bit stereo 44.1kHz, WAV={wav_bytes:,} B, "
        f"TAK-X -p2={takx_bytes:,} B / {ratio_pct:.2f}% PCM)"
    )
    print(f"  Scalar (TAKX_DISABLE_SIMD=1) runs (ms): {[round(x * 1000.0, 2) for x in scalar_times]}")
    print(f"  SIMD/NEON (default)          runs (ms): {[round(x * 1000.0, 2) for x in simd_times]}")
    print(
        f"  Median ({runs} runs): scalar={med_s * 1000.0:.2f} ms ({rt_s:.2f}x RT), "
        f"SIMD={med_n * 1000.0:.2f} ms ({rt_n:.2f}x RT), speedup={speedup:.2f}x [bit-exact SHA-256]"
    )


def main() -> int:
    parser = argparse.ArgumentParser(description="Measure single-threaded TAK-X decode speed (SIMD/NEON vs scalar).")
    parser.add_argument("--takc", required=True, help="Path to takc binary")
    parser.add_argument("--runs", type=int, default=5, help="Number of interleaved runs per case (default: 5)")
    parser.add_argument("--smoke", action="store_true", help="Short 1.0s / 1-run smoke check")
    args = parser.parse_args()

    takc = Path(args.takc).resolve()
    if not takc.is_file():
        print(f"ERROR: takc binary not found: {takc}", file=sys.stderr)
        return 1

    runs = 1 if args.smoke else max(1, args.runs)
    s16_sec = 1.0 if args.smoke else 30.0
    s24_sec = 1.0 if args.smoke else 15.0

    print(f"=== Hosted-runner decode benchmark ({platform.system()} {platform.machine()}, preset -p2, -tn1) ===")
    with tempfile.TemporaryDirectory(prefix="takx_arm64_bench_") as tmp:
        wd = Path(tmp)
        bench_case(takc, wd, "arm64_bench_s16_44k_st.wav", s16_sec, 16, runs)
        bench_case(takc, wd, "arm64_bench_s24_44k_st.wav", s24_sec, 24, runs)
    print("PASS [bench_arm64_decode]: all decodes bit-exact.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
