#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Pinned end-to-end stream-hash checks for output paths missed by stream_hashes.json.

Specifically exercises the cross-channel stereo rANS mode-2 planner fast path
(`plan_fast_rans16` with `mod_mode == 2`, `n_kb <= 4`, `slen <= 128`) where
sparse residual spikes land in `q in [256, 2047]` (negative escape offset).
Reverting `a0d0573`'s signed `int16_t esc_tab` fix changes the encoded `-p4`
stream bytes and fails this check even when `tests/conformance/stream_hashes.json`
still passes.

Usage:
    python tests/test_pinned_output_paths.py --takc build/bin/takc.exe
"""

from __future__ import annotations

import argparse
import hashlib
import math
import os
import platform
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# Deterministic 24-bit stereo 48 kHz waveform (4096 samples) triggering negative
# escape offsets in plan_fast_rans16 mod_mode=2 on the cross-channel child.
EXPECTED_WAV_SHA256 = "d2578bc8f9d77e7e9669328e212a64308b85280474f37b106a99c9c58e0ed149"
EXPECTED_STREAMS = {
    "p4": (7761, "ee7197143d01f8892fb738cd2d21fb6aeddea04ac4388fdf196b1e40a3690b74"),
    "p4m": (7488, "756f8948d7c9feac7c8e97db21d8a0c08c1a3ac7b538ba4c9cfd62aef5780a51"),
}


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def build_rans_mod2_neg_esc_wav(out_path: Path) -> bytes:
    n = 4096
    sr = 48000
    pcm = bytearray(n * 6)
    st = 0x62B3C4D5
    for i in range(n):
        st = (st * 1103515245 + 12345) & 0x7FFFFFFF
        n1 = ((st >> 16) & 31) - 16
        st = (st * 1103515245 + 12345) & 0x7FFFFFFF
        n2 = ((st >> 16) & 31) - 16
        t = 2.0 * math.pi * i / float(sr)
        base = 2000000.0 * math.sin(330.0 * t) + 750000.0 * math.sin(990.0 * t + 0.3)
        lv = int(base) + n1
        rv = int(0.95 * base) + n2
        if i % 256 == 96:
            lv += 1800
        if i % 128 in (17, 73):
            rv += 1100 if (i % 128 == 73) else -550
        lv = max(-8388608, min(8388607, lv))
        rv = max(-8388608, min(8388607, rv))
        pcm[i * 6 : i * 6 + 3] = (lv & 0xFFFFFF).to_bytes(3, "little")
        pcm[i * 6 + 3 : i * 6 + 6] = (rv & 0xFFFFFF).to_bytes(3, "little")
    dlen = len(pcm)
    hdr = struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF",
        36 + dlen,
        b"WAVE",
        b"fmt ",
        16,
        1,
        2,
        sr,
        sr * 6,
        6,
        24,
        b"data",
        dlen,
    )
    wav = hdr + bytes(pcm)
    out_path.write_bytes(wav)
    return wav


def resolve_takc(explicit: str | None) -> Path:
    candidates: list[Path] = []
    if explicit:
        candidates.append(Path(explicit))
    if os.environ.get("TAKC_BIN"):
        candidates.append(Path(os.environ["TAKC_BIN"]))
    for rel in ("build/bin/takc.exe", "build/bin/Release/takc.exe", "build/bin/takc", "takc.exe", "takc"):
        candidates.append(ROOT / rel)
    for p in candidates:
        if p.is_file():
            return p.resolve()
    raise FileNotFoundError("Could not find takc binary; pass --takc or set TAKC_BIN")


def run_cmd(cmd: list[str], env: dict[str, str]) -> subprocess.CompletedProcess[bytes]:
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, timeout=120)


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify pinned output paths missed by stream_hashes.json.")
    parser.add_argument("--takc", help="Path to takc binary.")
    args = parser.parse_args()

    takc = resolve_takc(args.takc)
    scalar_env = {**os.environ, "TAKX_DISABLE_SIMD": "1"}
    default_env = {k: v for k, v in os.environ.items() if k != "TAKX_DISABLE_SIMD"}

    passed = 0
    failed = 0

    def check(cond: bool, label: str, detail: str = "") -> None:
        nonlocal passed, failed
        if cond:
            passed += 1
            print(f"  [PASS] {label}" + (f" ({detail})" if detail else ""))
        else:
            failed += 1
            print(f"  [FAIL] {label}" + (f" ({detail})" if detail else ""))

    with tempfile.TemporaryDirectory(prefix="takx_pinned_paths_") as td:
        tmp = Path(td)
        wav_path = tmp / "rans_mod2_neg_esc.wav"
        wav_bytes = build_rans_mod2_neg_esc_wav(wav_path)
        wav_sha = sha256_bytes(wav_bytes)
        check(
            wav_sha == EXPECTED_WAV_SHA256,
            "input/rans_mod2_neg_esc.wav: SHA-256 matches pinned value",
            f"got={wav_sha[:12]} exp={EXPECTED_WAV_SHA256[:12]}",
        )

        for preset, (exp_len, exp_sha) in EXPECTED_STREAMS.items():
            out_sc = tmp / f"neg_esc_{preset}_sc.takx"
            dec_sc = tmp / f"neg_esc_{preset}_sc.wav"
            r_sc = run_cmd([str(takc), "-e", "-x", f"-{preset}", "-tn1", "-overwrite", "-q", str(wav_path), str(out_sc)], scalar_env)
            if r_sc.returncode != 0:
                check(False, f"rans_mod2_neg_esc/{preset}: scalar encode", r_sc.stderr.decode(errors="replace").strip())
                continue
            sc_bytes = out_sc.read_bytes()
            sc_sha = sha256_bytes(sc_bytes)
            check(
                len(sc_bytes) == exp_len and sc_sha == exp_sha,
                f"rans_mod2_neg_esc/{preset}: pinned stream hash (scalar -tn1)",
                (
                    f"got={sc_sha[:12]} ({len(sc_bytes)} B)"
                    if (len(sc_bytes) == exp_len and sc_sha == exp_sha)
                    else f"got={sc_sha} ({len(sc_bytes)} B) exp={exp_sha} ({exp_len} B) [platform={platform.system()}]"
                ),
            )

            rd_sc = run_cmd([str(takc), "-d", "-md5", "-overwrite", "-q", str(out_sc), str(dec_sc)], scalar_env)
            check(
                rd_sc.returncode == 0 and dec_sc.is_file() and dec_sc.read_bytes() == wav_bytes,
                f"rans_mod2_neg_esc/{preset}: bit-exact roundtrip (-d -md5)",
            )

            out_simd = tmp / f"neg_esc_{preset}_simd.takx"
            r_simd = run_cmd([str(takc), "-e", "-x", f"-{preset}", "-tn1", "-overwrite", "-q", str(wav_path), str(out_simd)], default_env)
            check(
                r_simd.returncode == 0 and out_simd.is_file() and out_simd.read_bytes() == sc_bytes,
                f"rans_mod2_neg_esc/{preset}: default SIMD == scalar",
            )

            out_mt = tmp / f"neg_esc_{preset}_mt.takx"
            r_mt = run_cmd([str(takc), "-e", "-x", f"-{preset}", "-tn4", "-overwrite", "-q", str(wav_path), str(out_mt)], default_env)
            check(
                r_mt.returncode == 0 and out_mt.is_file() and out_mt.read_bytes() == sc_bytes,
                f"rans_mod2_neg_esc/{preset}: thread determinism (-tn1 == -tn4)",
            )

    print(f"SUMMARY [pinned_output_paths]: PASS={passed}, FAIL={failed}, TOTAL={passed + failed}")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
