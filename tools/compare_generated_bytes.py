#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Byte-exact comparison across 10,000 deterministic generated inputs vs previous release.

Uses two isolated `multiprocessing` (`spawn`) worker pools so the previous release's
`libtakx` and the candidate's `libtakx` never occupy the same process address space.
Verifies candidate outputs decode back to exact generated PCM, compares full 64-hex
SHA-256 digests and lengths for every input (plus an optional `takc` CLI spot-check),
checks any differing preset against explicit structured declarations in `CHANGELOG.md`,
and fails on any unlisted difference or when `count < min_count`.
"""

from __future__ import annotations

import argparse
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
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = Path(__file__).resolve().parent
PY_BINDINGS = ROOT / "bindings" / "python"
for _p in (str(TOOLS_DIR), str(PY_BINDINGS)):
    if _p not in sys.path:
        sys.path.insert(0, _p)

from bench_public import canonical_wav_bytes, sha256_file
from compare_corpus_bytes import parse_changelog_byte_changes, read_version_string

# Weighted preset table (sums to 100): (label, preset_int, extra_search, max_compression)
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
SAMPLE_RATES: tuple[int, ...] = (8000, 16000, 22050, 44100, 48000, 96000)
EDGE_LENGTHS: tuple[int, ...] = (
    1, 2, 3, 4, 7, 8, 15, 16, 17, 31, 32, 33, 48, 63, 64, 65, 96,
    127, 128, 129, 192, 255, 256, 257, 320, 384, 448, 511, 512,
)
MULTIFRAME_INDICES: set[int] = {idx * 80 + 7 for idx in range(120)}


def _mix64(x: int) -> int:
    x &= 0xFFFFFFFFFFFFFFFF
    x = ((x ^ (x >> 30)) * 0xBF58476D1CE4E5B9) & 0xFFFFFFFFFFFFFFFF
    x = ((x ^ (x >> 27)) * 0x94D049BB133111EB) & 0xFFFFFFFFFFFFFFFF
    x = (x ^ (x >> 31)) & 0xFFFFFFFFFFFFFFFF
    return x


def _make_pcm(
    fmt_id: int,
    channels: int,
    n_frames: int,
    waveform: int,
    seed: int,
) -> bytes:
    total = n_frames * channels
    st = _mix64(seed)

    def next_u32() -> int:
        nonlocal st
        st = (st + 0x9E3779B97F4A7C15) & 0xFFFFFFFFFFFFFFFF
        return _mix64(st) & 0xFFFFFFFF

    # Generate normalized floats in [-1.0, 1.0] (or raw bit patterns for float edge case)
    if fmt_id == 0:  # uint8 [0..255]
        buf = bytearray(total)
        for i in range(total):
            ch = i % channels
            fr = i // channels
            if waveform == 0:
                v = 128
            elif waveform == 1:
                v = 128 + ((seed % 61) - 30)
            elif waveform == 2:
                v = (fr * 3 + ch * 17 + seed) & 0xFF
            elif waveform == 3:
                v = 255 if fr == (seed % max(1, n_frames)) else 128
            elif waveform == 4:
                ang = 2.0 * math.pi * ((200.0 + (seed % 700) + ch * 55.0) * fr / 44100.0)
                v = int(round(128.0 + 110.0 * math.sin(ang)))
            elif waveform == 5:
                ang = 2.0 * math.pi * (0.005 * fr + 0.0001 * fr * fr + ch * 0.13)
                v = int(round(128.0 + 100.0 * math.sin(ang)))
            elif waveform == 6:
                v = next_u32() & 0xFF
            elif waveform == 7:
                v = 128 + ((int(next_u32() % 17) - 8) + ((fr * 2 + ch) % 9 - 4))
            elif waveform == 8:
                v = 255 if ((fr + ch) & 1) == 0 else 0
            elif waveform == 9:
                v = (seed & 0xFF) if (next_u32() & 15) == 0 else 128
            elif waveform == 10:
                v = 220 if fr >= (n_frames // 2) else 36
            else:
                v = 0 if (i & 1) == 0 else 255
            buf[i] = max(0, min(255, v))
        return bytes(buf)

    if fmt_id in (1, 2, 3):  # signed int16, int24, int32
        max_pos = (1 << (8 * fmt_id + 7)) - 1
        min_neg = -(1 << (8 * fmt_id + 7))
        # Fast bulk generation for longer multi-frame inputs
        vals: list[int] = [0] * total
        if waveform == 0:
            pass
        elif waveform == 1:
            c = ((int(next_u32() % 1000) - 500) * (max_pos // 2048))
            vals = [c] * total
        elif waveform == 2:
            step = max(1, max_pos // max(1, n_frames))
            for fr in range(n_frames):
                base = min_neg + ((fr * step) % max_pos)
                for ch in range(channels):
                    vals[fr * channels + ch] = max(min_neg, min(max_pos, base + ch * 13))
        elif waveform == 3:
            imp_fr = seed % max(1, n_frames)
            for ch in range(channels):
                vals[imp_fr * channels + ch] = max_pos if (ch & 1) == 0 else min_neg
        elif waveform == 4:
            f0 = 180.0 + (seed % 900)
            f1 = 440.0 + ((seed * 37) % 1800)
            for fr in range(n_frames):
                t = fr / 44100.0
                s0 = math.sin(2.0 * math.pi * f0 * t)
                s1 = math.sin(2.0 * math.pi * f1 * t)
                for ch in range(channels):
                    v = int(round(max_pos * (0.55 * s0 + 0.30 * s1 * (1.0 if (ch & 1) == 0 else -1.0))))
                    vals[fr * channels + ch] = max(min_neg, min(max_pos, v))
        elif waveform == 5:
            for fr in range(n_frames):
                ph = 0.03 * fr + 0.0002 * fr * fr
                s = math.sin(ph)
                for ch in range(channels):
                    v = int(round(max_pos * 0.75 * s if (ch & 1) == 0 else max_pos * 0.75 * math.cos(ph)))
                    vals[fr * channels + ch] = max(min_neg, min(max_pos, v))
        elif waveform == 6:
            shift = 32 - (8 * fmt_id + 8)
            for i in range(total):
                raw = next_u32()
                if shift > 0:
                    raw >>= shift
                if raw > max_pos:
                    raw -= (1 << (8 * fmt_id + 8))
                vals[i] = max(min_neg, min(max_pos, raw))
        elif waveform == 7:
            prev = [0] * channels
            for fr in range(n_frames):
                for ch in range(channels):
                    n = (int(next_u32() % 65536) - 32768) * max(1, max_pos // 65536)
                    v = max(min_neg, min(max_pos, (prev[ch] * 3) // 4 + n // 2))
                    prev[ch] = v
                    vals[fr * channels + ch] = v
        elif waveform == 8:
            amp = max_pos
            for fr in range(n_frames):
                s = math.sin(2.0 * math.pi * 0.04 * fr) * 2.5
                v = max_pos if s >= 1.0 else (min_neg if s <= -1.0 else int(round(s * amp)))
                for ch in range(channels):
                    vals[fr * channels + ch] = v if (ch & 1) == 0 else max(min_neg, min(max_pos, -v))
        elif waveform == 9:
            for i in range(total):
                if (next_u32() & 31) == 0:
                    vals[i] = max_pos // 2 if (next_u32() & 1) else -(max_pos // 2)
        elif waveform == 10:
            half = n_frames // 2
            hi = max_pos // 3
            lo = -(max_pos // 3)
            for fr in range(n_frames):
                v = hi if fr >= half else lo
                for ch in range(channels):
                    vals[fr * channels + ch] = v
        else:
            for i in range(total):
                vals[i] = max_pos if ((i + seed) & 1) == 0 else min_neg

        if fmt_id == 1:
            return struct.pack(f"<{total}h", *vals)
        if fmt_id == 3:
            return struct.pack(f"<{total}i", *vals)
        out = bytearray(total * 3)
        for i, v in enumerate(vals):
            u = v & 0xFFFFFF
            off = i * 3
            out[off] = u & 0xFF
            out[off + 1] = (u >> 8) & 0xFF
            out[off + 2] = (u >> 16) & 0xFF
        return bytes(out)

    # FLOAT32 (fmt_id == 4) or FLOAT64 (fmt_id == 5)
    is_f32 = fmt_id == 4
    fvals: list[float] = [0.0] * total
    if waveform == 0:
        pass
    elif waveform == 1:
        fvals = [-0.0 if (seed & 1) else 0.125] * total
    elif waveform == 2:
        for fr in range(n_frames):
            v = -1.0 + 2.0 * fr / max(1, n_frames)
            for ch in range(channels):
                fvals[fr * channels + ch] = v
    elif waveform == 3:
        imp_fr = seed % max(1, n_frames)
        for ch in range(channels):
            fvals[imp_fr * channels + ch] = 1.5 if (ch & 1) == 0 else -1.5
    elif waveform == 4:
        for fr in range(n_frames):
            s = 0.7 * math.sin(2.0 * math.pi * 0.013 * fr) + 0.25 * math.sin(2.0 * math.pi * 0.047 * fr)
            for ch in range(channels):
                fvals[fr * channels + ch] = s if (ch & 1) == 0 else -s
    elif waveform == 5:
        for fr in range(n_frames):
            s = math.sin(0.02 * fr + 0.0003 * fr * fr)
            for ch in range(channels):
                fvals[fr * channels + ch] = s
    elif waveform == 6:
        for i in range(total):
            fvals[i] = (next_u32() / 2147483648.0) - 1.0
    elif waveform == 7:
        prev_f = [0.0] * channels
        for fr in range(n_frames):
            for ch in range(channels):
                n = (next_u32() / 2147483648.0) - 1.0
                v = 0.8 * prev_f[ch] + 0.2 * n
                prev_f[ch] = v
                fvals[fr * channels + ch] = v
    elif waveform == 8:
        for fr in range(n_frames):
            v = 1.8 if ((fr & 3) < 2) else -1.8
            for ch in range(channels):
                fvals[fr * channels + ch] = v
    elif waveform == 9:
        for i in range(total):
            if (next_u32() & 15) == 0:
                fvals[i] = 1e-40 if is_f32 else 1e-310  # subnormal
            elif (next_u32() & 7) == 0:
                fvals[i] = -0.0
    elif waveform == 10:
        half = n_frames // 2
        for fr in range(n_frames):
            v = 0.5 if fr >= half else -0.5
            for ch in range(channels):
                fvals[fr * channels + ch] = v
    else:
        specials = (0.0, -0.0, 1.0, -1.0, 2.5, 1e-40 if is_f32 else 1e-310, 1e-20, -1e-20)
        for i in range(total):
            fvals[i] = specials[(i + seed) % len(specials)]
    return struct.pack(f"<{total}{'f' if is_f32 else 'd'}", *fvals)


def generate_case(idx: int, seed: int) -> dict:
    h = _mix64(idx * 0xD1B54A32D192ED03 + seed * 0x94D049BB133111EB)
    preset_label, preset_int, extra_search, max_comp = PRESET_SCHEDULE[idx % len(PRESET_SCHEDULE)]
    fmt_id = FORMAT_IDS[idx % len(FORMAT_IDS)]
    channels = CHANNELS_TABLE[(h >> 8) % len(CHANNELS_TABLE)]
    sample_rate = SAMPLE_RATES[(h >> 16) % len(SAMPLE_RATES)]
    waveform = int((h >> 24) % 12)
    write_seek = bool((h >> 32) & 1)
    write_md5 = bool((h >> 33) & 1)
    adaptive = bool((h >> 34) & 1)
    with_tags = ((idx % 17) == 0)

    if idx in MULTIFRAME_INDICES:
        # Exercise real multi-frame boundaries without making runtime slow.
        if fmt_id == 4 and preset_int == 4:
            preset_label, preset_int, extra_search, max_comp = ("p4", 4, False, False)
            n_frames = 8300
        elif preset_int <= 2:
            n_frames = 8300 if preset_int == 0 else (12400 if preset_int == 1 else 16500)
        else:
            preset_label, preset_int, extra_search, max_comp = ("p0", 0, False, False)
            n_frames = 8300
        channels = 1 if (idx & 1) else 2
        sample_rate = 44100
    else:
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
) -> list[tuple[int, str, int, int, int, int, int, str]]:
    start_idx, end_idx, seed, lib_path, verify_decode = args
    if str(PY_BINDINGS) not in sys.path:
        sys.path.insert(0, str(PY_BINDINGS))
    import takx

    out: list[tuple[int, str, int, int, int, int, int, str]] = []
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
        sha = hashlib.sha256(encoded).hexdigest()
        if verify_decode:
            _dec_info, dec_pcm = _decode_bytes(takx, encoded, c["write_md5"], lib_path)
            if dec_pcm != c["pcm"]:
                raise RuntimeError(
                    f"Candidate bit-exact decode FAILED at idx={idx} "
                    f"({c['preset_label']}, {FORMAT_NAMES[c['fmt_id']]}, ch={c['channels']}, n={c['n_frames']})"
                )
        out.append((
            idx,
            c["preset_label"],
            c["fmt_id"],
            c["channels"],
            c["sample_rate"],
            c["n_frames"],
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
) -> list[tuple[int, str, int, int, int, int, int, str]]:
    ctx = multiprocessing.get_context("spawn")
    chunk = max(1, (count + workers * 4 - 1) // (workers * 4))
    tasks = [
        (s, min(count, s + chunk), seed, lib_path, verify_decode)
        for s in range(0, count, chunk)
    ]
    results: list[tuple[int, str, int, int, int, int, int, str]] = []
    with ctx.Pool(processes=workers) as pool:
        for part in pool.map(_worker_encode_range, tasks):
            results.extend(part)
    results.sort(key=lambda r: r[0])
    return results


def compare_results(
    base_res: list[tuple[int, str, int, int, int, int, int, str]],
    cand_res: list[tuple[int, str, int, int, int, int, int, str]],
    allowed: dict[tuple[str, str], set[str]],
    *,
    min_count: int = 0,
) -> dict:
    if len(base_res) != len(cand_res):
        raise RuntimeError(f"Result count mismatch: baseline={len(base_res)} vs candidate={len(cand_res)}")
    count = len(base_res)
    diffs: list[dict] = []
    listed_diffs: list[dict] = []
    unlisted_diffs: list[dict] = []
    presets_seen: set[str] = set()
    formats_seen: set[str] = set()

    for b, c in zip(base_res, cand_res):
        idx, preset_label, fmt_id, ch, sr, n_fr, b_len, b_sha = b
        c_idx, _, _, _, _, _, c_len, c_sha = c
        assert idx == c_idx
        presets_seen.add(preset_label)
        formats_seen.add(FORMAT_NAMES[fmt_id])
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
    passed = count_ok and (len(unlisted_diffs) == 0)
    return {
        "count": count,
        "min_count": min_count,
        "count_ok": count_ok,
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
                ("takx", p) for p in ("p0", "p1", "p2", "p2e", "p3", "p4", "p4m")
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
    lines = [
        "## Generated-Input Byte-Exact Comparison",
        "",
        f"- **Baseline:** `{doc['baseline_label']}` (`{doc['baseline_lib_sha256'][:12]}...`)",
        f"- **Candidate:** `{doc['candidate_lib_sha256'][:12]}...`",
        f"- **Library Pairs:** `{doc['equal_count']}/{doc['count']}` equal (min `{doc['min_count']}`, `diffs={doc['diff_count']}`, `listed={doc['listed_diff_count']}`, `unlisted={doc['unlisted_diff_count']}`)",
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


def run_self_test() -> int:
    passed = 0
    failed = 0

    def check(name: str, cond: bool, detail: str) -> None:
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
        len(fmts) == 6 and presets == {"p0", "p1", "p2", "p2e", "p3", "p4", "p4m"},
        f"fmts={sorted(fmts)} presets={sorted(presets)}",
    )

    # Verify extra_search=True case is labeled p2e and not authorized by takx/-p2
    allowed_only_p2 = parse_changelog_byte_changes("## [2.13.0]\n- Byte change: `takx/-p2` (`all`)\n", "2.13.0")
    p2e_base = [(0, "p2e", 1, 2, 44100, 64, 240, "a" * 64)]
    p2e_cand = [(0, "p2e", 1, 2, 44100, 64, 240, "b" * 64)]
    r_p2e_blocked = compare_results(p2e_base, p2e_cand, allowed_only_p2, min_count=1)
    allowed_p2e = parse_changelog_byte_changes("## [2.13.0]\n- Byte change: `takx/-p2e` (`all`)\n", "2.13.0")
    r_p2e_ok = compare_results(p2e_base, p2e_cand, allowed_p2e, min_count=1)
    check(
        "p2e_distinct_from_p2_allowlist",
        (r_p2e_blocked["passed"] is False) and (r_p2e_blocked["unlisted_diff_count"] == 1) and (r_p2e_ok["passed"] is True),
        f"p2_blocks_p2e={not r_p2e_blocked['passed']} p2e_allows_p2e={r_p2e_ok['passed']}",
    )

    sha_a = "a" * 64
    sha_b = "b" * 64
    base_rows = [
        (0, "p0", 0, 1, 44100, 64, 120, sha_a),
        (1, "p2", 1, 2, 44100, 64, 240, sha_a),
    ]
    # 2. Equal pass
    r_eq = compare_results(base_rows, list(base_rows), {}, min_count=2)
    check("equal_pairs_pass", r_eq["passed"] is True and r_eq["diff_count"] == 0, f"passed={r_eq['passed']}")

    # 3. 1-byte equal-length diff with empty changelog fails
    cand_diff = [
        (0, "p0", 0, 1, 44100, 64, 120, sha_b),
        (1, "p2", 1, 2, 44100, 64, 240, sha_a),
    ]
    r_fail = compare_results(base_rows, cand_diff, {}, min_count=2)
    check(
        "equal_len_1byte_diff_rejected",
        r_fail["passed"] is False and r_fail["unlisted_diff_count"] == 1,
        f"unlisted={r_fail['unlisted_diff_count']}",
    )

    # 4. Unlisted preset still fails when another preset is listed
    allowed_p2 = parse_changelog_byte_changes("## [2.13.0]\n- Byte change: `takx/-p2` (`all`)\n", "2.13.0")
    r_wrong = compare_results(base_rows, cand_diff, allowed_p2, min_count=2)
    check("unlisted_preset_rejected_with_other_listed", r_wrong["passed"] is False, f"unlisted={r_wrong['unlisted_diff_count']}")

    # 5. Listed preset passes while unlisted still fails
    cand_both = [
        (0, "p0", 0, 1, 44100, 64, 120, sha_b),
        (1, "p2", 1, 2, 44100, 64, 240, sha_b),
    ]
    r_mixed = compare_results(base_rows, cand_both, allowed_p2, min_count=2)
    check(
        "listed_allowed_unlisted_rejected",
        r_mixed["passed"] is False and r_mixed["listed_diff_count"] == 1 and r_mixed["unlisted_diff_count"] == 1,
        f"listed={r_mixed['listed_diff_count']} unlisted={r_mixed['unlisted_diff_count']}",
    )

    # 6. count < min_count fails
    r_low = compare_results(base_rows, list(base_rows), {}, min_count=3)
    check("below_min_count_rejected", r_low["passed"] is False and r_low["count_ok"] is False, f"count={r_low['count']} < 3")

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
        f"[gen_cmp] count={args.count} min_count={args.min_count} seed={args.seed} workers={workers} "
        f"baseline={args.baseline_label} version={current_version}",
        flush=True,
    )

    print("[gen_cmp] running isolated baseline pool...", flush=True)
    base_res = _run_isolated_pool(args.count, args.seed, str(base_lib), workers, verify_decode=False)
    print(f"[gen_cmp] baseline pool complete ({len(base_res)} outputs)", flush=True)

    print("[gen_cmp] running isolated candidate pool (with bit-exact decode verify)...", flush=True)
    cand_res = _run_isolated_pool(args.count, args.seed, str(cand_lib), workers, verify_decode=True)
    print(f"[gen_cmp] candidate pool complete ({len(cand_res)} outputs)", flush=True)

    report = compare_results(base_res, cand_res, allowed, min_count=args.min_count)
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
        f"diffs={report['diff_count']} listed={report['listed_diff_count']} "
        f"unlisted={report['unlisted_diff_count']} passed={report['passed']}",
        flush=True,
    )
    if not report["passed"]:
        if not report["count_ok"]:
            print(f"FAIL [compare_generated_bytes]: count {report['count']} < min_count {report['min_count']}", file=sys.stderr)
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
