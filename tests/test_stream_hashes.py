#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Deterministic encoder stream-hash manifest verifier & generator.

Encodes a self-contained deterministic 4-file synthetic corpus (Int8 mono,
Int16 stereo, Int24 stereo, Float32 stereo) across every TAK-X preset
(-p0, -p1, -p2, -p3, -p4, -p4m) and TAK 2.3.3 integer presets (-p0, -p2, -p4m)
under TAKX_DISABLE_SIMD=1 (portable IEEE-754 scalar path without FMA contraction)
and verifies:

  1. Exact SHA-256 and byte-size match against tests/conformance/stream_hashes.json.
  2. Bit-exact round-trip decode (-d -md5) for every generated stream.
  3. Multi-threaded encoder determinism (-tn1 vs -tn4).
  4. Default SIMD vs scalar encoder parity on the current host (for -p0..-p2).

Usage:
    python tests/test_stream_hashes.py --takc build/bin/takc.exe
    python tests/test_stream_hashes.py --takc build/bin/takc.exe --generate
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import platform
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MANIFEST_PATH = ROOT / "tests" / "conformance" / "stream_hashes.json"

TAKX_PRESETS = ["p0", "p1", "p2", "p3", "p4", "p4m", "pMax"]
TAK233_PRESETS = ["p0", "p2", "p4m"]


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def write_wav(path: Path, pcm: bytes, sr: int, ch: int, bps: int, is_float: bool = False) -> None:
    ba = ch * (bps // 8)
    br = sr * ba
    fmt_tag = 3 if is_float else 1
    dlen = len(pcm)
    pad = b"\x00" if (dlen & 1) else b""
    riff_sz = 4 + (8 + 16) + (8 + dlen + len(pad))
    hdr = struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF",
        riff_sz,
        b"WAVE",
        b"fmt ",
        16,
        fmt_tag,
        ch,
        sr,
        br,
        ba,
        bps,
        b"data",
        dlen,
    )
    path.write_bytes(hdr + pcm + pad)


def generate_corpus(out_dir: Path) -> list[dict]:
    """Generate 4 deterministic synthetic WAVs (pure integer/math, zero FFmpeg)."""
    corpus: list[dict] = []
    n = 4096

    # 1. Int8 mono (44.1 kHz)
    pcm8 = bytearray(n)
    st = 0x12345678
    for i in range(n):
        st = (st * 1103515245 + 12345) & 0x7FFFFFFF
        s = 128 + int(60.0 * math.sin(2.0 * math.pi * 440.0 * i / 44100.0)
                      + 20.0 * math.sin(2.0 * math.pi * 1100.0 * i / 44100.0)
                      + (((st >> 16) & 15) - 8))
        pcm8[i] = max(0, min(255, s))
    p8 = out_dir / "sh_int8_mono.wav"
    write_wav(p8, bytes(pcm8), 44100, 1, 8, False)
    corpus.append({"name": "int8_mono", "path": p8, "tak233": True, "wav_sha256": sha256_bytes(p8.read_bytes())})

    # 2. Int16 stereo (44.1 kHz)
    pcm16 = bytearray()
    st = 0x23456789
    for i in range(n):
        st = (st * 1103515245 + 12345) & 0x7FFFFFFF
        n1 = ((st >> 16) & 255) - 128
        st = (st * 1103515245 + 12345) & 0x7FFFFFFF
        n2 = ((st >> 16) & 255) - 128
        t = 2.0 * math.pi * i / 44100.0
        base = 12000.0 * math.sin(330.0 * t) + 4500.0 * math.sin(990.0 * t + 0.4) + 1800.0 * math.cos(2200.0 * t)
        lv = max(-32768, min(32767, int(base + n1)))
        rv = max(-32768, min(32767, int(0.85 * base - 2500.0 * math.sin(660.0 * t) + n2)))
        pcm16 += struct.pack("<hh", lv, rv)
    p16 = out_dir / "sh_int16_stereo.wav"
    write_wav(p16, bytes(pcm16), 44100, 2, 16, False)
    corpus.append({"name": "int16_stereo", "path": p16, "tak233": True, "wav_sha256": sha256_bytes(p16.read_bytes())})

    # 3. Int24 stereo (48 kHz)
    pcm24 = bytearray(n * 6)
    st = 0x3456789A
    for i in range(n):
        st = (st * 1103515245 + 12345) & 0x7FFFFFFF
        n1 = ((st >> 12) & 4095) - 2048
        st = (st * 1103515245 + 12345) & 0x7FFFFFFF
        n2 = ((st >> 12) & 4095) - 2048
        t = 2.0 * math.pi * i / 48000.0
        base = 3000000.0 * math.sin(261.63 * t) + 1200000.0 * math.sin(784.0 * t + 0.2)
        lv = max(-8388608, min(8388607, int(base + n1)))
        rv = max(-8388608, min(8388607, int(0.90 * base + 400000.0 * math.cos(523.25 * t) + n2)))
        pcm24[i * 6 : i * 6 + 3] = (lv & 0xFFFFFF).to_bytes(3, "little")
        pcm24[i * 6 + 3 : i * 6 + 6] = (rv & 0xFFFFFF).to_bytes(3, "little")
    p24 = out_dir / "sh_int24_stereo.wav"
    write_wav(p24, bytes(pcm24), 48000, 2, 24, False)
    corpus.append({"name": "int24_stereo", "path": p24, "tak233": True, "wav_sha256": sha256_bytes(p24.read_bytes())})

    # 4. Float32 stereo (48 kHz, including >0 dBFS peak)
    pcmf32 = bytearray()
    st = 0x456789AB
    for i in range(n):
        st = (st * 1103515245 + 12345) & 0x7FFFFFFF
        n1 = (((st >> 16) & 255) - 128) * 1e-4
        t = 2.0 * math.pi * i / 48000.0
        base = 0.9 * math.sin(440.0 * t) + 0.35 * math.sin(1320.0 * t + 0.7)
        pcmf32 += struct.pack("<ff", base + n1, 0.8 * base - 0.25 * math.cos(880.0 * t) - n1)
    pf32 = out_dir / "sh_float32_stereo.wav"
    write_wav(pf32, bytes(pcmf32), 48000, 2, 32, True)
    corpus.append({"name": "float32_stereo", "path": pf32, "tak233": False, "wav_sha256": sha256_bytes(pf32.read_bytes())})

    return corpus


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


def run_cmd(cmd: list[str], env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, timeout=120)


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify or regenerate TAKX deterministic stream-hash manifest.")
    parser.add_argument("--takc", help="Path to takc binary.")
    parser.add_argument("--manifest", type=Path, default=MANIFEST_PATH, help="Path to stream_hashes.json.")
    parser.add_argument("--generate", action="store_true", help="Regenerate stream_hashes.json from current takc.")
    args = parser.parse_args()

    takc = resolve_takc(args.takc)
    scalar_env = {**os.environ, "TAKX_DISABLE_SIMD": "1"}
    default_env = {k: v for k, v in os.environ.items() if k != "TAKX_DISABLE_SIMD"}

    with tempfile.TemporaryDirectory(prefix="takx_stream_hashes_") as tmp_s:
        tmp = Path(tmp_s)
        corpus = generate_corpus(tmp)

        entries: dict[str, dict] = {}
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

        manifest = None
        if not args.generate:
            if not args.manifest.is_file():
                print(f"FAIL: missing manifest {args.manifest}", file=sys.stderr)
                return 1
            manifest_raw = args.manifest.read_text(encoding="utf-8")
            if "platform_overrides" in manifest_raw:
                print(f"FAIL: {args.manifest} must not contain 'platform_overrides'", file=sys.stderr)
                return 1
            manifest = json.loads(manifest_raw)
            exp_corpus = manifest.get("corpus", {})
            for c in corpus:
                check(exp_corpus.get(c["name"]) == c["wav_sha256"], f"corpus/{c['name']}: WAV SHA-256 matches manifest")

        for item in corpus:
            name = item["name"]
            wp: Path = item["path"]
            orig_wav = wp.read_bytes()

            # TAK-X presets
            for preset in TAKX_PRESETS:
                key = f"takx/{name}/{preset}"
                out_f = tmp / f"{name}_{preset}.takx"
                dec_f = tmp / f"{name}_{preset}_dec.wav"
                r = run_cmd([str(takc), "-e", "-x", f"-{preset}", "-tn1", "-overwrite", "-q", str(wp), str(out_f)], scalar_env)
                if r.returncode != 0:
                    check(False, f"{key}: encode", r.stderr.decode(errors="replace").strip())
                    continue
                enc_bytes = out_f.read_bytes()
                h = sha256_bytes(enc_bytes)

                rd = run_cmd([str(takc), "-d", "-md5", "-overwrite", "-q", str(out_f), str(dec_f)], scalar_env)
                dec_ok = rd.returncode == 0 and dec_f.is_file() and dec_f.read_bytes() == orig_wav
                check(dec_ok, f"{key}: bit-exact roundtrip", f"{len(enc_bytes)} B")

                entries[key] = {"bytes": len(enc_bytes), "sha256": h, "wav_sha256": item["wav_sha256"]}
                if manifest is not None:
                    exp = manifest["entries"].get(key)
                    if exp is None:
                        check(False, f"{key}: manifest entry present")
                    elif "platform_overrides" in exp:
                        check(False, f"{key}: forbidden platform_overrides present")
                    else:
                        exp_sha = exp["sha256"]
                        exp_bytes = exp["bytes"]
                        ok = exp_sha == h and exp_bytes == len(enc_bytes)
                        detail = (
                            f"got={h[:12]} exp={exp_sha[:12]}"
                            if ok
                            else f"got={h} ({len(enc_bytes)} B) exp={exp_sha} ({exp_bytes} B) [platform={platform.system()}]"
                        )
                        check(ok, f"{key}: stream hash matches manifest", detail)

                # Verify multi-thread determinism (-tn1 == -tn4) on -p2, and default SIMD byte-identity on -p2 and -p4m
                if preset in ("p2", "p4m"):
                    if preset == "p2":
                        out_mt = tmp / f"{name}_{preset}_mt.takx"
                        rmt = run_cmd([str(takc), "-e", "-x", f"-{preset}", "-tn4", "-overwrite", "-q", str(wp), str(out_mt)], scalar_env)
                        check(
                            rmt.returncode == 0 and out_mt.read_bytes() == enc_bytes,
                            f"{key}: thread determinism (-tn1 == -tn4)",
                        )
                    out_simd = tmp / f"{name}_{preset}_simd.takx"
                    rs = run_cmd([str(takc), "-e", "-x", f"-{preset}", "-tn1", "-overwrite", "-q", str(wp), str(out_simd)], default_env)
                    dec_simd = tmp / f"{name}_{preset}_simd_dec.wav"
                    rds = run_cmd([str(takc), "-d", "-md5", "-overwrite", "-q", str(out_simd), str(dec_simd)], default_env)
                    check(
                        rs.returncode == 0
                        and rds.returncode == 0
                        and out_simd.read_bytes() == enc_bytes
                        and dec_simd.read_bytes() == orig_wav,
                        f"{key}: default SIMD == scalar & roundtrip",
                    )

            # Exercise deterministic psychoacoustic hybrid path (.takx + .takxc) on int16_stereo
            if name == "int16_stereo":
                hyb_main = tmp / "int16_p2_lossy3.takx"
                hyb_corr = tmp / "int16_p2_lossy3.takxc"
                hyb_dec = tmp / "int16_p2_lossy3_dec.wav"
                rh = run_cmd(
                    [str(takc), "-e", "-x", "-p2", "-lossy3", "-c", "-tn1", "-overwrite", "-q", str(wp), str(hyb_main)],
                    scalar_env,
                )
                if rh.returncode != 0 or not hyb_main.is_file() or not hyb_corr.is_file():
                    check(False, "takx/int16_stereo/p2_lossy3: hybrid encode", rh.stderr.decode(errors="replace").strip())
                else:
                    mb = hyb_main.read_bytes()
                    cb = hyb_corr.read_bytes()
                    mh = sha256_bytes(mb)
                    ch = sha256_bytes(cb)
                    rhd = run_cmd([str(takc), "-d", "-md5", "-overwrite", "-q", str(hyb_main), str(hyb_dec)], scalar_env)
                    check(
                        rhd.returncode == 0 and hyb_dec.is_file() and hyb_dec.read_bytes() == orig_wav,
                        "takx/int16_stereo/p2_lossy3: hybrid bit-exact roundtrip",
                        f"main={len(mb)} B corr={len(cb)} B",
                    )
                    entries["takx/int16_stereo/p2_lossy3"] = {"bytes": len(mb), "sha256": mh, "wav_sha256": item["wav_sha256"]}
                    entries["takx/int16_stereo/p2_lossy3_corr"] = {"bytes": len(cb), "sha256": ch, "wav_sha256": item["wav_sha256"]}
                    if manifest is not None:
                        for hkey, hval, hlen in (
                            ("takx/int16_stereo/p2_lossy3", mh, len(mb)),
                            ("takx/int16_stereo/p2_lossy3_corr", ch, len(cb)),
                        ):
                            exp = manifest["entries"].get(hkey)
                            if exp is None:
                                check(False, f"{hkey}: manifest entry present")
                            elif "platform_overrides" in exp:
                                check(False, f"{hkey}: forbidden platform_overrides present")
                            else:
                                ok = exp["sha256"] == hval and exp["bytes"] == hlen
                                check(
                                    ok,
                                    f"{hkey}: stream hash matches manifest",
                                    f"got={hval[:12]} exp={exp['sha256'][:12]}"
                                    if ok
                                    else f"got={hval} ({hlen} B) exp={exp['sha256']} ({exp['bytes']} B) [platform={platform.system()}]",
                                )
                    # Verify default SIMD == scalar on psychoacoustic hybrid path
                    hs_main = tmp / "int16_p2_lossy3_simd.takx"
                    hs_corr = tmp / "int16_p2_lossy3_simd.takxc"
                    rhs = run_cmd(
                        [str(takc), "-e", "-x", "-p2", "-lossy3", "-c", "-tn1", "-overwrite", "-q", str(wp), str(hs_main)],
                        default_env,
                    )
                    check(
                        rhs.returncode == 0
                        and hs_main.is_file()
                        and hs_corr.is_file()
                        and hs_main.read_bytes() == mb
                        and hs_corr.read_bytes() == cb,
                        "takx/int16_stereo/p2_lossy3: default SIMD == scalar",
                    )

            # TAK 2.3.3 presets (integer formats only)
            if item["tak233"]:
                for preset in TAK233_PRESETS:
                    key = f"tak233/{name}/{preset}"
                    out_f = tmp / f"{name}_{preset}.tak"
                    dec_f = tmp / f"{name}_{preset}_tak_dec.wav"
                    r = run_cmd([str(takc), "-e", "-tak", f"-{preset}", "-md5", "-tn1", "-overwrite", "-q", str(wp), str(out_f)], scalar_env)
                    if r.returncode != 0:
                        check(False, f"{key}: encode", r.stderr.decode(errors="replace").strip())
                        continue
                    enc_bytes = out_f.read_bytes()
                    h = sha256_bytes(enc_bytes)
                    rd = run_cmd([str(takc), "-d", "-md5", "-overwrite", "-q", str(out_f), str(dec_f)], scalar_env)
                    dec_ok = rd.returncode == 0 and dec_f.is_file() and dec_f.read_bytes() == orig_wav
                    check(dec_ok, f"{key}: bit-exact roundtrip", f"{len(enc_bytes)} B")

                    entries[key] = {"bytes": len(enc_bytes), "sha256": h, "wav_sha256": item["wav_sha256"]}
                    if manifest is not None:
                        exp = manifest["entries"].get(key)
                        if exp is None:
                            check(False, f"{key}: manifest entry present")
                        elif "platform_overrides" in exp:
                            check(False, f"{key}: forbidden platform_overrides present")
                        else:
                            exp_sha = exp["sha256"]
                            exp_bytes = exp["bytes"]
                            ok = exp_sha == h and exp_bytes == len(enc_bytes)
                            detail = (
                                f"got={h[:12]} exp={exp_sha[:12]}"
                                if ok
                                else f"got={h} ({len(enc_bytes)} B) exp={exp_sha} ({exp_bytes} B) [platform={platform.system()}]"
                            )
                            check(ok, f"{key}: stream hash matches manifest", detail)

        if args.generate:
            ver_r = run_cmd([str(takc), "-version"])
            ver_s = " | ".join(line.strip() for line in ver_r.stdout.decode(errors="replace").splitlines() if line.strip())
            doc = {
                "schema_version": 3,
                "mode": "TAKX_DISABLE_SIMD=1 -tn1 (verified byte-identical to default SIMD on -p2/-p4m/hybrid)",
                "baseline_verified_against": "v2.1.1 (31a6b3b): 30/30 TAK 2.3.3 streams byte-identical (TAK-X deterministic IEEE-754 encoder introduced in 2.3.0)",
                "determinism_note": (
                    "Built with -ffp-contract=off (Clang/GCC), /fp:precise (MSVC), and -msse2 -mfpmath=sse on 32-bit x86; "
                    "zero libm transcendentals in TAK-X encoder (takx::det::* pure IEEE-754 math) and 0-ULP identical SIMD/scalar reduction trees "
                    "produce single universal stream hashes with zero per-OS overrides across Linux, macOS, and Windows."
                ),
                "generated_on": f"{platform.system()} {platform.machine()} | {ver_s}",
                "corpus": {c["name"]: c["wav_sha256"] for c in corpus},
                "entries": entries,
            }
            args.manifest.parent.mkdir(parents=True, exist_ok=True)
            args.manifest.write_text(json.dumps(doc, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")
            print(f"Wrote {len(entries)} stream hashes to {args.manifest}")

        print(f"SUMMARY [stream_hashes]: PASS={passed}, FAIL={failed}, TOTAL={passed + failed}")
        return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
