#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Reproducible compression & decode-throughput benchmark runner for TAKX Audio Codec.

Uses only the Python 3 standard library. Measures corpus size, % of raw PCM,
percentage-point deltas vs Reference TAK 2.3.3 -p4m and FLAC -8 (FFmpeg),
encode speed, and 1-thread / auto WAV decode speed (median of N runs after
warmup), while verifying bit-exact PCM identity on every lossless codec.

Examples:
    # Benchmark any directory of WAV files (and optional long WAV for decode timing):
    python tools/benchmark.py --dir /path/to/wavs --long /path/to/long_180s.wav

    # Reproduce a synthetic benchmark from tests/generate_test_wavs.py:
    python tests/generate_test_wavs.py
    python tools/benchmark.py --dir test_matrix --glob "44100_2ch_16b_*.wav"

    # Reproduce the Extended Mastering & High-Resolution Formats table:
    python tools/benchmark.py --extended
"""

from __future__ import annotations

import argparse
import array
import json
import math
import os
import platform
import random
import shutil
import statistics
import struct
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


@dataclass
class WavMeta:
    path: Path
    sample_rate: int
    channels: int
    bits_per_sample: int
    is_float: bool
    n_frames: int
    pcm_bytes: int

    @property
    def duration_s(self) -> float:
        return self.n_frames / self.sample_rate if self.sample_rate > 0 else 0.0

    @property
    def fmt_label(self) -> str:
        kind = "Float" if self.is_float else "Int"
        return f"{kind}{self.bits_per_sample}, {self.channels}ch, {self.sample_rate} Hz"

    @property
    def ffmpeg_pcm_codec(self) -> str:
        if self.is_float:
            return "pcm_f64le" if self.bits_per_sample == 64 else "pcm_f32le"
        return {8: "pcm_u8", 16: "pcm_s16le", 24: "pcm_s24le", 32: "pcm_s32le"}[self.bits_per_sample]


def parse_wav_meta_and_pcm(path: Path, need_pcm: bool = False) -> tuple[WavMeta, bytes]:
    raw = path.read_bytes()
    if len(raw) < 12 or raw[:4] not in (b"RIFF", b"RF64") or raw[8:12] != b"WAVE":
        raise ValueError(f"Not a valid RIFF/RF64 WAVE file: {path}")
    pos = 12
    ds64_data_sz: int | None = None
    channels = 0
    sr = 0
    bps = 0
    is_float = False
    pcm = b""
    data_sz = 0
    while pos + 8 <= len(raw):
        cid = raw[pos : pos + 4]
        csz = struct.unpack_from("<I", raw, pos + 4)[0]
        pos += 8
        if cid == b"ds64" and csz >= 16:
            ds64_data_sz = struct.unpack_from("<Q", raw, pos + 8)[0]
        elif cid == b"fmt " and csz >= 16:
            ftag, channels, sr, _br, _ba, bps = struct.unpack_from("<HHIIHH", raw, pos)
            if ftag == 3:
                is_float = True
            elif ftag == 0xFFFE and csz >= 40:
                sub_tag = struct.unpack_from("<H", raw, pos + 24)[0]
                is_float = sub_tag == 3
            else:
                is_float = False
        elif cid == b"data":
            actual_sz = ds64_data_sz if (csz == 0xFFFFFFFF and ds64_data_sz is not None) else csz
            data_sz = actual_sz
            if need_pcm:
                pcm = raw[pos : pos + actual_sz]
            break
        pos += csz + (csz & 1)
    frame_bytes = channels * (bps // 8)
    n_frames = data_sz // frame_bytes if frame_bytes > 0 else 0
    meta = WavMeta(
        path=path,
        sample_rate=sr,
        channels=channels,
        bits_per_sample=bps,
        is_float=is_float,
        n_frames=n_frames,
        pcm_bytes=data_sz,
    )
    return meta, pcm


def write_wav(path: Path, pcm_bytes: bytes, sr: int, ch: int, bps: int, is_float: bool = False) -> None:
    ba = ch * (bps // 8)
    br = sr * ba
    ext = ch > 2
    fmt_sz = 40 if ext else 16
    if ext:
        guid = (
            b"\x03\x00\x00\x00\x00\x00\x10\x00\x80\x00\x00\xAA\x00\x38\x9B\x71"
            if is_float
            else b"\x01\x00\x00\x00\x00\x00\x10\x00\x80\x00\x00\xAA\x00\x38\x9B\x71"
        )
        fmt_body = struct.pack("<HHIIHHHHI", 0xFFFE, ch, sr, br, ba, bps, 22, bps, 0) + guid
    else:
        fmt_body = struct.pack("<HHIIHH", 3 if is_float else 1, ch, sr, br, ba, bps)
    dlen = len(pcm_bytes)
    pad = b"\x00" if (dlen & 1) else b""
    riff_sz = 4 + (8 + fmt_sz) + (8 + dlen + len(pad))
    with path.open("wb") as f:
        f.write(struct.pack("<4sI4s", b"RIFF", riff_sz, b"WAVE"))
        f.write(struct.pack("<4sI", b"fmt ", fmt_sz))
        f.write(fmt_body)
        f.write(struct.pack("<4sI", b"data", dlen))
        f.write(pcm_bytes)
        f.write(pad)


def resolve_takc(explicit: str | None) -> Path:
    candidates: list[Path] = []
    if explicit:
        candidates.append(Path(explicit))
    env_bin = os.environ.get("TAKC_BIN")
    if env_bin:
        candidates.append(Path(env_bin))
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
    raise FileNotFoundError("Could not find built takc binary; pass --takc or build first.")


def resolve_ref_takc(explicit: str | None) -> Path | None:
    for cand in (
        explicit,
        os.environ.get("TAKC_EXE"),
        str(ROOT / "Reference" / "Applications" / "Takc.exe"),
    ):
        if cand and Path(cand).is_file():
            return Path(cand).resolve()
    return None


def ref_cmd_prefix(ref_takc: Path) -> list[str]:
    return [str(ref_takc)] if os.name == "nt" else ["wine", str(ref_takc)]


def get_cpu_name() -> str:
    if os.name == "nt":
        try:
            r = subprocess.run(
                ["powershell", "-NoProfile", "-Command", "(Get-CimInstance Win32_Processor).Name"],
                capture_output=True,
                text=True,
                timeout=10,
            )
            if r.returncode == 0 and r.stdout.strip():
                return r.stdout.strip().splitlines()[0]
        except Exception:
            pass
    elif sys.platform == "darwin":
        try:
            r = subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True, text=True, timeout=5)
            if r.returncode == 0 and r.stdout.strip():
                return r.stdout.strip()
        except Exception:
            pass
    else:
        cpuinfo = Path("/proc/cpuinfo")
        if cpuinfo.is_file():
            for line in cpuinfo.read_text(errors="replace").splitlines():
                if line.lower().startswith("model name"):
                    return line.split(":", 1)[1].strip()
    return platform.processor() or platform.machine()


def get_tool_versions(takc: Path, ref_takc: Path | None, has_ffmpeg: bool) -> dict[str, str]:
    info: dict[str, str] = {}
    info["Host"] = f"{get_cpu_name()} ({os.cpu_count() or '?'} logical CPUs, {platform.system()} {platform.machine()})"
    info["Python"] = platform.python_version()

    r = subprocess.run([str(takc), "-version"], capture_output=True, text=True)
    info["takc"] = " | ".join(line.strip() for line in r.stdout.splitlines() if line.strip()) or "unknown"

    if ref_takc:
        env = {**os.environ, "WINEDEBUG": "-all"}
        r2 = subprocess.run(ref_cmd_prefix(ref_takc) + ["-version"], capture_output=True, text=True, env=env)
        first = " | ".join(line.strip() for line in (r2.stdout + "\n" + r2.stderr).splitlines() if line.strip())
        info["Reference Takc.exe"] = first[:120] if first else str(ref_takc.name)
    else:
        info["Reference Takc.exe"] = "not installed (skipped)"

    if has_ffmpeg:
        r3 = subprocess.run(["ffmpeg", "-version"], capture_output=True, text=True)
        info["FFmpeg"] = r3.stdout.splitlines()[0].strip() if r3.stdout else "unknown"
    else:
        info["FFmpeg"] = "not installed (skipped)"
    return info


def run_timed(cmd: list[str], env: dict[str, str] | None = None) -> float:
    t0 = time.perf_counter()
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    dt = time.perf_counter() - t0
    if r.returncode != 0:
        err = (r.stderr or r.stdout).decode(errors="replace").strip()
        raise RuntimeError(f"Command failed ({r.returncode}): {' '.join(cmd)}\n{err[:400]}")
    return dt


def build_codec_specs(takc: Path, ref_takc: Path | None, has_ffmpeg: bool, preset_mode: str) -> list[dict]:
    specs: list[dict] = []
    takc_s = str(takc)
    ref_env = {**os.environ, "WINEDEBUG": "-all"}

    if preset_mode == "full":
        takx_presets = [("TAK-X v2.1 `-p4m`", "-p4m", False),
                        ("TAK-X v2.1 `-p3`", "-p3", False),
                        ("TAK-X v2.1 `-p2`", "-p2", True),
                        ("TAK-X v2.1 `-p1`", "-p1", True),
                        ("TAK-X v2.1 `-p0`", "-p0", True)]
        compat_presets = [("TAKX (TAK 2.3.3 mode) `-p4m`", "-p4m", True),
                          ("TAKX (TAK 2.3.3 mode) `-p2`", "-p2", True)]
        ref_presets = [("Reference TAK 2.3.3 `-p4m`", "-p4m"),
                       ("Reference TAK 2.3.3 `-p2`", "-p2")]
    else:
        takx_presets = [("TAK-X v2.1 `-p4m`", "-p4m", True),
                        ("TAK-X v2.1 `-p2`", "-p2", True),
                        ("TAK-X v2.1 `-p0`", "-p0", True)]
        compat_presets = [("TAKX (TAK 2.3.3 mode) `-p2`", "-p2", True)]
        ref_presets = [("Reference TAK 2.3.3 `-p4m`", "-p4m")]

    for name, flag, bench_dec in takx_presets:
        specs.append({
            "name": name,
            "key": f"takx_{flag[1:]}",
            "ext": ".takx",
            "bench_dec": bench_dec,
            "enc": lambda w, o, fl=flag: ([takc_s, "-e", "-x", fl, "-overwrite", "-q", str(w), str(o)], None),
            "dec1": lambda i, d, _m: ([takc_s, "-d", "-tn1", "-overwrite", "-q", str(i), str(d)], None),
            "deca": lambda i, d, _m: ([takc_s, "-d", "-overwrite", "-q", str(i), str(d)], None),
        })

    for name, flag, bench_dec in compat_presets:
        specs.append({
            "name": name,
            "key": f"compat_{flag[1:]}",
            "ext": ".tak",
            "bench_dec": bench_dec,
            "enc": lambda w, o, fl=flag: ([takc_s, "-e", "-tak", fl, "-md5", "-overwrite", "-q", str(w), str(o)], None),
            "dec1": lambda i, d, _m: ([takc_s, "-d", "-tn1", "-overwrite", "-q", str(i), str(d)], None),
            "deca": lambda i, d, _m: ([takc_s, "-d", "-overwrite", "-q", str(i), str(d)], None),
        })

    if ref_takc:
        pref = ref_cmd_prefix(ref_takc)
        for name, flag in ref_presets:
            specs.append({
                "name": name,
                "key": f"ref_{flag[1:]}",
                "ext": ".tak",
                "bench_dec": True,
                "enc": lambda w, o, fl=flag, p=pref: (p + ["-e", fl, "-overwrite", "-silent", str(w), str(o)], ref_env),
                "dec1": lambda i, d, _m, p=pref: (p + ["-d", "-overwrite", "-silent", str(i), str(d)], ref_env),
                "deca": None,
            })

    if has_ffmpeg:
        specs.append({
            "name": "WavPack `-hh` (FFmpeg)",
            "key": "wv_hh",
            "ext": ".wv",
            "bench_dec": True,
            "enc": lambda w, o: (["ffmpeg", "-nostdin", "-y", "-v", "error", "-i", str(w), "-c:a", "wavpack", "-compression_level", "6", str(o)], None),
            "dec1": lambda i, d, m: (["ffmpeg", "-nostdin", "-y", "-v", "error", "-threads", "1", "-i", str(i), "-f", "wav", "-c:a", m.ffmpeg_pcm_codec, str(d)], None),
            "deca": lambda i, d, m: (["ffmpeg", "-nostdin", "-y", "-v", "error", "-i", str(i), "-f", "wav", "-c:a", m.ffmpeg_pcm_codec, str(d)], None),
        })
        specs.append({
            "name": "FLAC `-8` (FFmpeg)",
            "key": "flac_8",
            "ext": ".flac",
            "bench_dec": True,
            "enc": lambda w, o: (["ffmpeg", "-nostdin", "-y", "-v", "error", "-i", str(w), "-c:a", "flac", "-compression_level", "8", str(o)], None),
            "dec1": lambda i, d, m: (["ffmpeg", "-nostdin", "-y", "-v", "error", "-threads", "1", "-i", str(i), "-f", "wav", "-c:a", m.ffmpeg_pcm_codec, str(d)], None),
            "deca": lambda i, d, m: (["ffmpeg", "-nostdin", "-y", "-v", "error", "-i", str(i), "-f", "wav", "-c:a", m.ffmpeg_pcm_codec, str(d)], None),
        })

    return specs


def bench_corpus(
    wav_dir: Path,
    glob_pat: str,
    long_wav: Path | None,
    takc: Path,
    ref_takc: Path | None,
    has_ffmpeg: bool,
    runs: int,
    preset_mode: str,
    skip_decode: bool,
    verify: bool,
    time_all_decodes: bool,
    json_out: dict | None = None,
) -> int:
    wav_paths = sorted(p for p in wav_dir.glob(glob_pat) if p.is_file())
    if not wav_paths:
        print(f"No WAV files matched '{glob_pat}' in {wav_dir}", file=sys.stderr)
        return 1

    metas: list[WavMeta] = []
    ref_pcms: dict[Path, bytes] = {}
    for wp in wav_paths:
        m, pcm = parse_wav_meta_and_pcm(wp, need_pcm=verify)
        metas.append(m)
        if verify:
            ref_pcms[wp] = pcm

    total_pcm = sum(m.pcm_bytes for m in metas)
    total_dur = sum(m.duration_s for m in metas)

    long_meta: WavMeta | None = None
    long_pcm = b""
    if long_wav:
        long_meta, long_pcm = parse_wav_meta_and_pcm(long_wav, need_pcm=verify)

    versions = get_tool_versions(takc, ref_takc, has_ffmpeg)
    print("## Benchmark Environment\n")
    for k, v in versions.items():
        print(f"- **{k}**: `{v}`")

    print(f"\n## Corpus Manifest ({len(metas)} files, {total_dur:.2f} s, {total_pcm:,} bytes PCM)\n")
    print("| File | Format | Duration (s) | PCM Bytes |")
    print("| :--- | :--- | ---: | ---: |")
    for m in metas:
        print(f"| `{m.path.name}` | {m.fmt_label} | `{m.duration_s:.2f}` | `{m.pcm_bytes:,}` |")
    if long_meta:
        print(
            f"\nDecode throughput file: `{long_meta.path.name}` "
            f"({long_meta.fmt_label}, {long_meta.duration_s:.2f} s, {long_meta.pcm_bytes:,} bytes PCM)\n"
        )

    specs = build_codec_specs(takc, ref_takc, has_ffmpeg, preset_mode)
    rows: list[dict] = []

    with tempfile.TemporaryDirectory(prefix="takx_bench_") as tmp_s:
        tmp = Path(tmp_s)
        for spec in specs:
            enc_dir = tmp / spec["key"]
            enc_dir.mkdir(parents=True, exist_ok=True)
            total_bytes = 0
            total_enc_s = 0.0
            encoded_pairs: list[tuple[WavMeta, Path]] = []

            for idx, m in enumerate(metas):
                out_f = enc_dir / f"t{idx:03d}{spec['ext']}"
                cmd, env = spec["enc"](m.path, out_f)
                dt = run_timed(cmd, env)
                total_enc_s += dt
                total_bytes += out_f.stat().st_size
                encoded_pairs.append((m, out_f))

            if verify:
                for idx, (m, ef) in enumerate(encoded_pairs):
                    dec_f = enc_dir / f"v{idx:03d}.wav"
                    cmd, env = spec["dec1"](ef, dec_f, m)
                    run_timed(cmd, env)
                    _dm, dec_pcm = parse_wav_meta_and_pcm(dec_f, need_pcm=True)
                    if dec_pcm != ref_pcms[m.path]:
                        raise RuntimeError(f"BIT-EXACT VERIFICATION FAILED for {spec['name']} on {m.path.name}")
                    dec_f.unlink(missing_ok=True)

            dec1_ms: float | None = None
            dec1_rt: float | None = None
            deca_ms: float | None = None
            deca_rt: float | None = None

            do_dec = (not skip_decode) and (time_all_decodes or spec["bench_dec"])
            if do_dec:
                if long_meta:
                    long_enc = enc_dir / f"long{spec['ext']}"
                    cmd, env = spec["enc"](long_meta.path, long_enc)
                    run_timed(cmd, env)
                    targets = [(long_meta, long_enc)]
                    dec_dur = long_meta.duration_s
                    if verify:
                        vlong = enc_dir / "long_verify.wav"
                        cmd, env = spec["dec1"](long_enc, vlong, long_meta)
                        run_timed(cmd, env)
                        _dm, lpcm = parse_wav_meta_and_pcm(vlong, need_pcm=True)
                        if lpcm != long_pcm:
                            raise RuntimeError(f"BIT-EXACT VERIFICATION FAILED for {spec['name']} on {long_meta.path.name}")
                        vlong.unlink(missing_ok=True)
                else:
                    targets = encoded_pairs
                    dec_dur = total_dur

                def time_decode_fn(fn) -> tuple[float, float]:
                    # 1 warmup pass + `runs` timed passes
                    times: list[float] = []
                    for r_i in range(runs + 1):
                        t_sum = 0.0
                        for ti, (tm, tef) in enumerate(targets):
                            out_w = enc_dir / f"dec_{ti}.wav"
                            c, e = fn(tef, out_w, tm)
                            t_sum += run_timed(c, e)
                            out_w.unlink(missing_ok=True)
                        if r_i > 0:
                            times.append(t_sum)
                    med = statistics.median(times)
                    return med * 1000.0, (dec_dur / med if med > 0 else 0.0)

                dec1_ms, dec1_rt = time_decode_fn(spec["dec1"])
                if spec["deca"] is not None:
                    deca_ms, deca_rt = time_decode_fn(spec["deca"])

            rows.append({
                "name": spec["name"],
                "key": spec["key"],
                "bytes": total_bytes,
                "ratio": 100.0 * total_bytes / total_pcm,
                "enc_rt": total_dur / total_enc_s if total_enc_s > 0 else 0.0,
                "dec1_ms": dec1_ms,
                "dec1_rt": dec1_rt,
                "deca_ms": deca_ms,
                "deca_rt": deca_rt,
                "has_auto": spec["deca"] is not None,
            })

    rows.sort(key=lambda r: r["bytes"])
    ref_p4m_ratio = next((r["ratio"] for r in rows if r["key"] == "ref_p4m"), None)
    flac_ratio = next((r["ratio"] for r in rows if r["key"] == "flac_8"), None)

    print("\n## Results\n")
    dec_label = f"{long_meta.duration_s:.0f}s WAV Decode" if long_meta else "Corpus WAV Decode"
    cols = ["Codec", "Corpus Size (Bytes)", "Ratio (% PCM)"]
    if ref_p4m_ratio is not None:
        cols.append("vs Ref TAK `-p4m`")
    if flac_ratio is not None:
        cols.append("vs FLAC `-8` (FFmpeg)")
    cols.append("Encode Speed")
    if not skip_decode:
        cols.extend([f"{dec_label} (1-thr)", f"{dec_label} (auto)"])

    print("| " + " | ".join(cols) + " |")
    print("| :--- | " + " | ".join(["---:"] * (len(cols) - 1)) + " |")

    for r in rows:
        vals = [r["name"], f"`{r['bytes']:,}`", f"`{r['ratio']:.2f}%`"]
        if ref_p4m_ratio is not None:
            d = r["ratio"] - ref_p4m_ratio
            vals.append(f"`{d:+.2f} pp`" if abs(d) >= 0.005 else "`0.00 pp`")
        if flac_ratio is not None:
            d = r["ratio"] - flac_ratio
            vals.append(f"`{d:+.2f} pp`" if abs(d) >= 0.005 else "`0.00 pp`")
        vals.append(f"`{r['enc_rt']:.1f}x` RT")
        if not skip_decode:
            if r["dec1_rt"] is not None:
                vals.append(f"`{r['dec1_rt']:.1f}x` RT (`{r['dec1_ms']:.0f} ms`)")
            else:
                vals.append("—")
            if not r["has_auto"]:
                vals.append("N/A (1-thr)")
            elif r["deca_rt"] is not None:
                vals.append(f"`{r['deca_rt']:.1f}x` RT (`{r['deca_ms']:.0f} ms`)")
            else:
                vals.append("—")
        print("| " + " | ".join(vals) + " |")

    print(f"\nAll lossless outputs verified bit-exact: {'yes' if verify else 'skipped'}")
    if json_out is not None:
        json_out["versions"] = versions
        json_out["corpus"] = {
            "pcm_bytes": total_pcm,
            "total_duration_s": round(total_dur, 6),
            "files": [
                {
                    "name": m.path.name,
                    "format": m.fmt_label,
                    "duration_s": round(m.duration_s, 6),
                    "pcm_bytes": m.pcm_bytes,
                }
                for m in metas
            ],
            "long_file": (
                {
                    "name": long_meta.path.name,
                    "format": long_meta.fmt_label,
                    "duration_s": round(long_meta.duration_s, 6),
                    "pcm_bytes": long_meta.pcm_bytes,
                }
                if long_meta
                else None
            ),
            "ref_tak_codec": "Reference TAK 2.3.3 -p4m" if ref_p4m_ratio is not None else None,
            "flac_codec": "FLAC -8 (FFmpeg)" if flac_ratio is not None else None,
            "verified": verify,
            "rows": [
                {
                    "codec": r["name"].replace("`", ""),
                    "key": r["key"],
                    "bytes": r["bytes"],
                    "ratio_pct": round(r["ratio"], 6),
                    "vs_ref_pp": round(r["ratio"] - ref_p4m_ratio, 6) if ref_p4m_ratio is not None else None,
                    "vs_flac_pp": round(r["ratio"] - flac_ratio, 6) if flac_ratio is not None else None,
                    "encode_rt": round(r["enc_rt"], 3),
                    "decode_1t_ms": round(r["dec1_ms"], 3) if r["dec1_ms"] is not None else None,
                    "decode_1t_rt": round(r["dec1_rt"], 3) if r["dec1_rt"] is not None else None,
                    "decode_auto_ms": round(r["deca_ms"], 3) if r["deca_ms"] is not None else None,
                    "decode_auto_rt": round(r["deca_rt"], 3) if r["deca_rt"] is not None else None,
                }
                for r in rows
            ],
        }
    return 0


def generate_extended_cases(out_dir: Path) -> list[tuple[str, Path]]:
    """Deterministically generate 7 extended high-res/float/multichannel WAVs.
    Returns list of (label, wav_path)."""
    sr = 44100
    n = sr * 2
    two_pi = 2.0 * math.pi
    rng = random.Random(20261205)

    # Smooth musical harmonic stereo base + light dither/noise + transient
    L = [0.0] * n
    R = [0.0] * n
    for i in range(n):
        t = two_pi * i / sr
        s = (
            0.40 * math.sin(130.81 * t)
            + 0.25 * math.sin(261.63 * t + 0.3)
            + 0.14 * math.sin(392.44 * t + 0.7)
            + 0.07 * math.sin(659.25 * t + 1.1)
        )
        n1 = 0.002 * rng.gauss(0.0, 1.0)
        n2 = 0.002 * rng.gauss(0.0, 1.0)
        L[i] = max(-0.98, min(0.98, 0.72 * s + n1))
        R[i] = max(-0.98, min(0.98, 0.68 * s + 0.10 * math.sin(220.0 * t) + n2))

    def to_bytes(typecode: str, vals: list) -> bytes:
        a = array.array(typecode, vals)
        if sys.byteorder != "little":
            a.byteswap()
        return a.tobytes()

    cases: list[tuple[str, Path]] = []

    # 1. 32-bit Integer PCM (24-bit DAW stem left-shifted into 32-bit container)
    i32_vals = []
    for l_v, r_v in zip(L, R):
        i32_vals.append(int(round(l_v * 8388607.0)) << 8)
        i32_vals.append(int(round(r_v * 8388607.0)) << 8)
    p1 = out_dir / "ext_int32_24in32.wav"
    write_wav(p1, to_bytes("i", i32_vals), sr, 2, 32, is_float=False)
    cases.append(("32-bit Integer PCM (24->32 DAW)", p1))

    # 2. 32-bit IEEE Float (24-bit origin DAW stem)
    f32_24 = []
    for l_v, r_v in zip(L, R):
        f32_24.append(round(l_v * 8388607.0) / 8388608.0)
        f32_24.append(round(r_v * 8388607.0) / 8388608.0)
    p2 = out_dir / "ext_float32_daw.wav"
    write_wav(p2, to_bytes("f", f32_24), sr, 2, 32, is_float=True)
    cases.append(("32-bit IEEE Float (DAW stem)", p2))

    # 3. 32-bit IEEE Float (+3 dB >0 dBFS peaks)
    f32_hot = []
    gain = 10.0 ** (3.0 / 20.0)
    for l_v, r_v in zip(L, R):
        f32_hot.append(l_v * gain)
        f32_hot.append(r_v * gain)
    p3 = out_dir / "ext_float32_plus3db.wav"
    write_wav(p3, to_bytes("f", f32_hot), sr, 2, 32, is_float=True)
    cases.append(("32-bit IEEE Float (`+3 dB` >0 dBFS)", p3))

    # 4. 64-bit IEEE Double (24-bit origin DAW stem)
    p4 = out_dir / "ext_float64_daw.wav"
    write_wav(p4, to_bytes("d", f32_24), sr, 2, 64, is_float=True)
    cases.append(("64-bit IEEE Double (DAW stem)", p4))

    # 5. 64-bit IEEE Double (+3 dB full 53-bit precision)
    f64_hot = []
    for l_v, r_v in zip(L, R):
        f64_hot.append(l_v * gain * 1.0000001234567)
        f64_hot.append(r_v * gain * 0.9999998765432)
    p5 = out_dir / "ext_float64_plus3db.wav"
    write_wav(p5, to_bytes("d", f64_hot), sr, 2, 64, is_float=True)
    cases.append(("64-bit IEEE Double (`+3 dB` 53-bit)", p5))

    # 6. 16-Channel 48 kHz 16-bit Multitrack (1.0 s)
    n16 = 48000
    stems = [
        [0.45 * math.sin(two_pi * (110.0 * (k + 1)) * i / 48000.0) for i in range(n16)]
        for k in range(4)
    ]
    rng16 = random.Random(1616)
    m16 = array.array("h", [0]) * (n16 * 16)
    for i in range(n16):
        for c in range(16):
            s0 = stems[c % 4][i]
            s1 = stems[(c + 1) % 4][max(0, i - (c % 5))]
            v = int(round((0.70 * s0 + 0.25 * s1 + 0.01 * rng16.gauss(0.0, 1.0)) * 32767.0))
            m16[i * 16 + c] = max(-32768, min(32767, v))
    if sys.byteorder != "little":
        m16.byteswap()
    p6 = out_dir / "ext_16ch_48k.wav"
    write_wav(p6, m16.tobytes(), 48000, 16, 16, is_float=False)
    cases.append(("16-Channel 48 kHz Multitrack", p6))

    # 7. 384 kHz 24-bit Stereo (0.5 s)
    n384 = 192000
    rng384 = random.Random(384)
    raw24 = bytearray(n384 * 6)
    for i in range(n384):
        t = two_pi * i / 384000.0
        base = 0.55 * math.sin(440.0 * t) + 0.25 * math.sin(1320.0 * t + 0.4) + 0.10 * math.sin(4400.0 * t)
        lv = max(-8388608, min(8388607, int(round((base + 0.0005 * rng384.gauss(0.0, 1.0)) * 8388607.0))))
        rv = max(-8388608, min(8388607, int(round((0.92 * base + 0.04 * math.cos(880.0 * t) + 0.0005 * rng384.gauss(0.0, 1.0)) * 8388607.0))))
        raw24[i * 6 : i * 6 + 3] = (lv & 0xFFFFFF).to_bytes(3, "little")
        raw24[i * 6 + 3 : i * 6 + 6] = (rv & 0xFFFFFF).to_bytes(3, "little")
    p7 = out_dir / "ext_384k_24b.wav"
    write_wav(p7, bytes(raw24), 384000, 2, 24, is_float=False)
    cases.append(("384 kHz 24-bit Stereo", p7))

    return cases


def _probe_ffmpeg_lossless(
    wp: Path,
    meta: WavMeta,
    orig_pcm: bytes,
    out_path: Path,
    enc_args: list[str],
    dec_path: Path,
    verify: bool,
) -> tuple[int | None, str]:
    """Attempt lossless encode (and bit-exact decode verification) via FFmpeg.
    Returns (encoded_bytes_or_None, display_string). Reports 'Unsupported' when
    FFmpeg refuses the format OR cannot round-trip exact PCM bit-for-bit."""
    try:
        run_timed(["ffmpeg", "-nostdin", "-y", "-v", "error", "-i", str(wp)] + enc_args + [str(out_path)])
    except RuntimeError:
        return None, "Unsupported (`>8 ch`)" if meta.channels > 8 and "flac" in enc_args else "Unsupported"

    if verify:
        try:
            run_timed(
                [
                    "ffmpeg",
                    "-nostdin",
                    "-y",
                    "-v",
                    "error",
                    "-i",
                    str(out_path),
                    "-f",
                    "wav",
                    "-c:a",
                    meta.ffmpeg_pcm_codec,
                    str(dec_path),
                ]
            )
            _dm, dpcm = parse_wav_meta_and_pcm(dec_path, need_pcm=True)
            dec_path.unlink(missing_ok=True)
            if dpcm != orig_pcm:
                return None, "Unsupported"
        except (RuntimeError, ValueError):
            dec_path.unlink(missing_ok=True)
            return None, "Unsupported"

    sz = out_path.stat().st_size
    return sz, f"`{100.0 * sz / meta.pcm_bytes:.2f}%`"


def _probe_tak233_lossless(
    takc: Path,
    wp: Path,
    meta: WavMeta,
    orig_pcm: bytes,
    out_path: Path,
    dec_path: Path,
    verify: bool,
) -> tuple[int | None, str]:
    """Attempt TAK 2.3.3 lossless encode (and bit-exact decode verification).
    Reports 'Unsupported' only when takc refuses the format or fails bit-exact check."""
    try:
        run_timed([str(takc), "-e", "-tak", "-p2", "-overwrite", "-q", str(wp), str(out_path)])
    except RuntimeError:
        out_path.unlink(missing_ok=True)
        return None, "Unsupported"

    if verify:
        try:
            run_timed([str(takc), "-d", "-overwrite", "-q", str(out_path), str(dec_path)])
            _dm, dpcm = parse_wav_meta_and_pcm(dec_path, need_pcm=True)
            dec_path.unlink(missing_ok=True)
            if dpcm != orig_pcm:
                return None, "Unsupported"
        except (RuntimeError, ValueError):
            dec_path.unlink(missing_ok=True)
            return None, "Unsupported"

    sz = out_path.stat().st_size
    return sz, f"`{100.0 * sz / meta.pcm_bytes:.2f}%`"


def bench_extended(
    takc: Path,
    has_ffmpeg: bool,
    verify: bool,
    json_out: dict | None = None,
) -> int:
    versions = get_tool_versions(takc, None, has_ffmpeg)
    print("## Extended Mastering & High-Resolution Formats (Synthetic Deterministic Corpus)\n")
    for k, v in versions.items():
        if k != "Reference Takc.exe":
            print(f"- **{k}**: `{v}`")
    print()

    print("| Format | TAK-X v2.1 `-p2` | TAK-X v2.1 `-p4` | WavPack `-hh` (FFmpeg) | FLAC `-8` (FFmpeg) | TAK 2.3.3 |")
    print("| :--- | ---: | ---: | ---: | ---: | :---: |")

    ext_rows: list[dict] = []
    with tempfile.TemporaryDirectory(prefix="takx_ext_") as tmp_s:
        tmp = Path(tmp_s)
        cases = generate_extended_cases(tmp)
        for label, wp in cases:
            meta, orig_pcm = parse_wav_meta_and_pcm(wp, need_pcm=verify)
            pcm_b = meta.pcm_bytes

            def enc_takx(preset: str) -> tuple[int, str]:
                out_f = tmp / f"{wp.stem}_{preset}.takx"
                run_timed([str(takc), "-e", "-x", f"-{preset}", "-overwrite", "-q", str(wp), str(out_f)])
                if verify:
                    dec_f = tmp / f"{wp.stem}_{preset}_dec.wav"
                    run_timed([str(takc), "-d", "-md5", "-overwrite", "-q", str(out_f), str(dec_f)])
                    _dm, dpcm = parse_wav_meta_and_pcm(dec_f, need_pcm=True)
                    if dpcm != orig_pcm:
                        raise RuntimeError(f"Extended verify failed on {label} ({preset})")
                    dec_f.unlink(missing_ok=True)
                sz = out_f.stat().st_size
                return sz, f"`{100.0 * sz / pcm_b:.2f}%`"

            p2_b, p2_str = enc_takx("p2")
            p4_b, p4_str = enc_takx("p4")

            if has_ffmpeg:
                wv_b, wv_str = _probe_ffmpeg_lossless(
                    wp,
                    meta,
                    orig_pcm,
                    tmp / f"{wp.stem}.wv",
                    ["-c:a", "wavpack", "-compression_level", "6"],
                    tmp / f"{wp.stem}_wv_dec.wav",
                    verify,
                )
                fl_args = ["-c:a", "flac", "-compression_level", "8"]
                if meta.bits_per_sample == 32 and not meta.is_float:
                    fl_args += ["-strict", "-2"]
                fl_b, fl_str = _probe_ffmpeg_lossless(
                    wp,
                    meta,
                    orig_pcm,
                    tmp / f"{wp.stem}.flac",
                    fl_args,
                    tmp / f"{wp.stem}_fl_dec.wav",
                    verify,
                )
            else:
                wv_b, wv_str = None, "N/A (no ffmpeg)"
                fl_b, fl_str = None, "N/A (no ffmpeg)"

            tak_b, tak_str = _probe_tak233_lossless(
                takc,
                wp,
                meta,
                orig_pcm,
                tmp / f"{wp.stem}.tak",
                tmp / f"{wp.stem}_tak_dec.wav",
                verify,
            )

            print(f"| {label} | {p2_str} | **{p4_str}** | {wv_str} | {fl_str} | {tak_str} |")
            ext_rows.append(
                {
                    "format": label.replace("`", ""),
                    "pcm_bytes": pcm_b,
                    "takx_p2_bytes": p2_b,
                    "takx_p2_ratio_pct": round(100.0 * p2_b / pcm_b, 6),
                    "takx_p4_bytes": p4_b,
                    "takx_p4_ratio_pct": round(100.0 * p4_b / pcm_b, 6),
                    "wavpack_bytes": wv_b,
                    "wavpack_ratio_pct": round(100.0 * wv_b / pcm_b, 6) if wv_b is not None else None,
                    "wavpack_status": wv_str.replace("`", ""),
                    "flac_bytes": fl_b,
                    "flac_ratio_pct": round(100.0 * fl_b / pcm_b, 6) if fl_b is not None else None,
                    "flac_status": fl_str.replace("`", ""),
                    "tak233_bytes": tak_b,
                    "tak233_ratio_pct": round(100.0 * tak_b / pcm_b, 6) if tak_b is not None else None,
                    "tak233_status": tak_str.replace("`", ""),
                }
            )

    print(f"\nAll supported lossless outputs verified bit-exact: {'yes' if verify else 'skipped'}")
    if json_out is not None:
        json_out.setdefault("versions", versions)
        json_out["extended"] = {"verified": verify, "rows": ext_rows}
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Reproducible benchmark runner for TAKX Audio Codec.")
    parser.add_argument("--dir", type=Path, help="Directory of WAV files to benchmark.")
    parser.add_argument("--glob", default="*.wav", help="Filename glob inside --dir (default: *.wav).")
    parser.add_argument("--long", type=Path, help="Optional long WAV file for dedicated WAV decode throughput timing.")
    parser.add_argument("--extended", action="store_true", help="Run deterministic Extended Mastering & High-Res benchmark.")
    parser.add_argument("--takc", help="Path to built takc binary.")
    parser.add_argument("--ref-takc", help="Optional path to reference Takc.exe.")
    parser.add_argument("--no-ref", action="store_true", help="Skip Reference Takc.exe even if installed locally.")
    parser.add_argument("--runs", type=int, default=3, help="Timed decode runs after 1 warmup (default: 3).")
    parser.add_argument("--presets", choices=("full", "fast"), default="full", help="Preset matrix to run.")
    parser.add_argument("--skip-decode", action="store_true", help="Skip WAV decode timing.")
    parser.add_argument("--time-all-decodes", action="store_true", help="Measure decode speed for every preset including -p3/-p4m.")
    parser.add_argument("--no-verify", action="store_true", help="Skip bit-exact PCM verification.")
    parser.add_argument("--json", type=Path, dest="json_path", help="Write structured benchmark results to JSON file.")
    args = parser.parse_args()

    if not args.dir and not args.extended:
        parser.error("Specify --dir <wav_dir> and/or --extended.")

    takc = resolve_takc(args.takc)
    ref_takc = None if args.no_ref else resolve_ref_takc(args.ref_takc)
    has_ffmpeg = shutil.which("ffmpeg") is not None

    json_data: dict | None = {} if args.json_path else None
    rc = 0
    if args.dir:
        rc |= bench_corpus(
            wav_dir=args.dir,
            glob_pat=args.glob,
            long_wav=args.long,
            takc=takc,
            ref_takc=ref_takc,
            has_ffmpeg=has_ffmpeg,
            runs=args.runs,
            preset_mode=args.presets,
            skip_decode=args.skip_decode,
            verify=not args.no_verify,
            time_all_decodes=args.time_all_decodes,
            json_out=json_data,
        )
    if args.extended:
        if args.dir:
            print()
        rc |= bench_extended(takc=takc, has_ffmpeg=has_ffmpeg, verify=not args.no_verify, json_out=json_data)

    if args.json_path and json_data is not None:
        args.json_path.parent.mkdir(parents=True, exist_ok=True)
        args.json_path.write_text(json.dumps(json_data, indent=2) + "\n", encoding="utf-8")
        print(f"\nWrote JSON results to {args.json_path}")
    return rc


if __name__ == "__main__":
    sys.exit(main())
