#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Interleaved Windows competitor speed-ratio benchmark for TAKX Audio Codec.

Compares TAK-X `-p4m` (single-threaded `-tn1` and auto-threaded `-tn0`) encode
and decode throughput against pinned reference `FLAC 1.5.0 -8` (1-thr default) and
native `Reference TAK 2.3.3 -p4m` (`-tn1`) on Public Corpus v1 using rotated
interleaved iterations and median-of-N timing.

Verifies deterministic compressed byte counts across all iterations and
bit-exact decoded PCM identity against the pinned source WAVs on every codec.
No hosted-runner absolute seconds or milliseconds are emitted by the rendered
Markdown tables.
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from bench_public import extract_wav_pcm, load_manifest, prepare_excerpts, sha256_file, validate_manifest

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_MANIFEST = ROOT / "tools" / "public_corpus.json"

SCHEMA_V1_CODEC_ORDER = ("takx_p4m_1thr", "takx_p4m_auto", "flac_8", "ref_tak_p4m")

SCHEMA_V1_RATIO_SPECS = (
    (
        "takx_p4m_1thr_vs_flac_8",
        "takx_p4m_1thr",
        "flac_8",
        "TAK-X `-p4m` (`-tn1`)",
        "FLAC 1.5.0 `-8` (1-thr)",
    ),
    (
        "takx_p4m_1thr_vs_ref_tak_p4m",
        "takx_p4m_1thr",
        "ref_tak_p4m",
        "TAK-X `-p4m` (`-tn1`)",
        "Reference TAK 2.3.3 `-p4m` (`-tn1`)",
    ),
    (
        "takx_p4m_auto_vs_flac_8",
        "takx_p4m_auto",
        "flac_8",
        "TAK-X `-p4m` (`-tn0` auto)",
        "FLAC 1.5.0 `-8` (1-thr)",
    ),
    (
        "takx_p4m_auto_vs_ref_tak_p4m",
        "takx_p4m_auto",
        "ref_tak_p4m",
        "TAK-X `-p4m` (`-tn0` auto)",
        "Reference TAK 2.3.3 `-p4m` (`-tn1`)",
    ),
)

SCHEMA_V2_CODEC_ORDER = (
    "takx_p0_1thr",
    "takx_p0_auto",
    "takx_p2_1thr",
    "takx_p2_auto",
    "takx_p4m_1thr",
    "takx_p4m_auto",
    "flac_8",
    "ref_tak_p0",
    "ref_tak_p2",
    "ref_tak_p4m",
)

SCHEMA_V2_RATIO_SPECS = (
    (
        "takx_p0_1thr_vs_flac_8",
        "takx_p0_1thr",
        "flac_8",
        "TAK-X `-p0` (`-tn1`)",
        "FLAC 1.5.0 `-8` (1-thr)",
    ),
    (
        "takx_p0_1thr_vs_ref_tak_p0",
        "takx_p0_1thr",
        "ref_tak_p0",
        "TAK-X `-p0` (`-tn1`)",
        "Reference TAK 2.3.3 `-p0` (`-tn1`)",
    ),
    (
        "takx_p0_auto_vs_flac_8",
        "takx_p0_auto",
        "flac_8",
        "TAK-X `-p0` (`-tn0` auto)",
        "FLAC 1.5.0 `-8` (1-thr)",
    ),
    (
        "takx_p0_auto_vs_ref_tak_p0",
        "takx_p0_auto",
        "ref_tak_p0",
        "TAK-X `-p0` (`-tn0` auto)",
        "Reference TAK 2.3.3 `-p0` (`-tn1`)",
    ),
    (
        "takx_p2_1thr_vs_flac_8",
        "takx_p2_1thr",
        "flac_8",
        "TAK-X `-p2` (`-tn1`)",
        "FLAC 1.5.0 `-8` (1-thr)",
    ),
    (
        "takx_p2_1thr_vs_ref_tak_p2",
        "takx_p2_1thr",
        "ref_tak_p2",
        "TAK-X `-p2` (`-tn1`)",
        "Reference TAK 2.3.3 `-p2` (`-tn1`)",
    ),
    (
        "takx_p2_auto_vs_flac_8",
        "takx_p2_auto",
        "flac_8",
        "TAK-X `-p2` (`-tn0` auto)",
        "FLAC 1.5.0 `-8` (1-thr)",
    ),
    (
        "takx_p2_auto_vs_ref_tak_p2",
        "takx_p2_auto",
        "ref_tak_p2",
        "TAK-X `-p2` (`-tn0` auto)",
        "Reference TAK 2.3.3 `-p2` (`-tn1`)",
    ),
    (
        "takx_p4m_1thr_vs_flac_8",
        "takx_p4m_1thr",
        "flac_8",
        "TAK-X `-p4m` (`-tn1`)",
        "FLAC 1.5.0 `-8` (1-thr)",
    ),
    (
        "takx_p4m_1thr_vs_ref_tak_p4m",
        "takx_p4m_1thr",
        "ref_tak_p4m",
        "TAK-X `-p4m` (`-tn1`)",
        "Reference TAK 2.3.3 `-p4m` (`-tn1`)",
    ),
    (
        "takx_p4m_auto_vs_flac_8",
        "takx_p4m_auto",
        "flac_8",
        "TAK-X `-p4m` (`-tn0` auto)",
        "FLAC 1.5.0 `-8` (1-thr)",
    ),
    (
        "takx_p4m_auto_vs_ref_tak_p4m",
        "takx_p4m_auto",
        "ref_tak_p4m",
        "TAK-X `-p4m` (`-tn0` auto)",
        "Reference TAK 2.3.3 `-p4m` (`-tn1`)",
    ),
)

CODEC_ORDER = SCHEMA_V2_CODEC_ORDER
RATIO_SPECS = SCHEMA_V2_RATIO_SPECS
FAST_ENCODE_CODECS = ("flac_8", "ref_tak_p0", "ref_tak_p2", "ref_tak_p4m", "takx_p0_1thr", "takx_p0_auto")


def specs_for_schema(schema_version: int) -> tuple[tuple[str, ...], tuple[tuple[str, str, str, str, str], ...]]:
    if schema_version == 1:
        return SCHEMA_V1_CODEC_ORDER, SCHEMA_V1_RATIO_SPECS
    if schema_version == 2:
        return SCHEMA_V2_CODEC_ORDER, SCHEMA_V2_RATIO_SPECS
    raise ValueError(f"Unsupported competitor timing schema_version: {schema_version!r}")


def _get_version_line(cmd: list[str]) -> str:
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    for line in proc.stdout.splitlines():
        s = line.strip()
        if s:
            return s[:160]
    return "unknown"


def _get_cpu_model() -> str:
    if os.name == "nt":
        try:
            proc = subprocess.run(
                ["powershell", "-NoProfile", "-Command", "(Get-CimInstance Win32_Processor).Name"],
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                text=True,
                timeout=10,
            )
            if proc.returncode == 0 and proc.stdout.strip():
                return proc.stdout.strip().splitlines()[0].strip()
        except Exception:
            pass
    return platform.processor() or platform.machine()


def _build_codec_defs(takc_bin: Path, flac_bin: Path, ref_takc_bin: Path) -> dict[str, dict]:
    takc_s = str(takc_bin.resolve())
    flac_s = str(flac_bin.resolve())
    ref_s = str(ref_takc_bin.resolve())
    return {
        "takx_p0_1thr": {
            "label": "TAK-X -p0 (-tn1)",
            "ext": ".takx",
            "enc_cli": "takc -e -x -p0 -tn1 -overwrite -q",
            "dec_cli": "takc -d -tn1 -overwrite -q",
            "enc_cmd": lambda i, o, b=takc_s: [b, "-e", "-x", "-p0", "-tn1", "-overwrite", "-q", str(i), str(o)],
            "dec_cmd": lambda i, o, b=takc_s: [b, "-d", "-tn1", "-overwrite", "-q", str(i), str(o)],
        },
        "takx_p0_auto": {
            "label": "TAK-X -p0 (-tn0)",
            "ext": ".takx",
            "enc_cli": "takc -e -x -p0 -tn0 -overwrite -q",
            "dec_cli": "takc -d -tn0 -overwrite -q",
            "enc_cmd": lambda i, o, b=takc_s: [b, "-e", "-x", "-p0", "-tn0", "-overwrite", "-q", str(i), str(o)],
            "dec_cmd": lambda i, o, b=takc_s: [b, "-d", "-tn0", "-overwrite", "-q", str(i), str(o)],
        },
        "takx_p2_1thr": {
            "label": "TAK-X -p2 (-tn1)",
            "ext": ".takx",
            "enc_cli": "takc -e -x -p2 -tn1 -overwrite -q",
            "dec_cli": "takc -d -tn1 -overwrite -q",
            "enc_cmd": lambda i, o, b=takc_s: [b, "-e", "-x", "-p2", "-tn1", "-overwrite", "-q", str(i), str(o)],
            "dec_cmd": lambda i, o, b=takc_s: [b, "-d", "-tn1", "-overwrite", "-q", str(i), str(o)],
        },
        "takx_p2_auto": {
            "label": "TAK-X -p2 (-tn0)",
            "ext": ".takx",
            "enc_cli": "takc -e -x -p2 -tn0 -overwrite -q",
            "dec_cli": "takc -d -tn0 -overwrite -q",
            "enc_cmd": lambda i, o, b=takc_s: [b, "-e", "-x", "-p2", "-tn0", "-overwrite", "-q", str(i), str(o)],
            "dec_cmd": lambda i, o, b=takc_s: [b, "-d", "-tn0", "-overwrite", "-q", str(i), str(o)],
        },
        "takx_p4m_1thr": {
            "label": "TAK-X -p4m (-tn1)",
            "ext": ".takx",
            "enc_cli": "takc -e -x -p4m -tn1 -overwrite -q",
            "dec_cli": "takc -d -tn1 -overwrite -q",
            "enc_cmd": lambda i, o, b=takc_s: [b, "-e", "-x", "-p4m", "-tn1", "-overwrite", "-q", str(i), str(o)],
            "dec_cmd": lambda i, o, b=takc_s: [b, "-d", "-tn1", "-overwrite", "-q", str(i), str(o)],
        },
        "takx_p4m_auto": {
            "label": "TAK-X -p4m (-tn0)",
            "ext": ".takx",
            "enc_cli": "takc -e -x -p4m -tn0 -overwrite -q",
            "dec_cli": "takc -d -tn0 -overwrite -q",
            "enc_cmd": lambda i, o, b=takc_s: [b, "-e", "-x", "-p4m", "-tn0", "-overwrite", "-q", str(i), str(o)],
            "dec_cmd": lambda i, o, b=takc_s: [b, "-d", "-tn0", "-overwrite", "-q", str(i), str(o)],
        },
        "flac_8": {
            "label": "FLAC 1.5.0 -8 (1-thr)",
            "ext": ".flac",
            "enc_cli": "flac -f -s -8 --no-padding",
            "dec_cli": "flac -d -f -s",
            "enc_cmd": lambda i, o, b=flac_s: [b, "-f", "-s", "-8", "--no-padding", "-o", str(o), str(i)],
            "dec_cmd": lambda i, o, b=flac_s: [b, "-d", "-f", "-s", "-o", str(o), str(i)],
        },
        "ref_tak_p0": {
            "label": "Reference TAK 2.3.3 -p0 (-tn1)",
            "ext": ".tak",
            "enc_cli": "Takc.exe -e -p0 -tn1 -overwrite -silent",
            "dec_cli": "Takc.exe -d -overwrite -silent",
            "enc_cmd": lambda i, o, b=ref_s: [b, "-e", "-p0", "-tn1", "-overwrite", "-silent", str(i), str(o)],
            "dec_cmd": lambda i, o, b=ref_s: [b, "-d", "-overwrite", "-silent", str(i), str(o)],
        },
        "ref_tak_p2": {
            "label": "Reference TAK 2.3.3 -p2 (-tn1)",
            "ext": ".tak",
            "enc_cli": "Takc.exe -e -p2 -tn1 -overwrite -silent",
            "dec_cli": "Takc.exe -d -overwrite -silent",
            "enc_cmd": lambda i, o, b=ref_s: [b, "-e", "-p2", "-tn1", "-overwrite", "-silent", str(i), str(o)],
            "dec_cmd": lambda i, o, b=ref_s: [b, "-d", "-overwrite", "-silent", str(i), str(o)],
        },
        "ref_tak_p4m": {
            "label": "Reference TAK 2.3.3 -p4m (-tn1)",
            "ext": ".tak",
            "enc_cli": "Takc.exe -e -p4m -tn1 -overwrite -silent",
            "dec_cli": "Takc.exe -d -overwrite -silent",
            "enc_cmd": lambda i, o, b=ref_s: [b, "-e", "-p4m", "-tn1", "-overwrite", "-silent", str(i), str(o)],
            "dec_cmd": lambda i, o, b=ref_s: [b, "-d", "-overwrite", "-silent", str(i), str(o)],
        },
    }


def _run_encode_pass(codec_key: str, cdef: dict, tracks: list[dict], out_dir: Path) -> tuple[float, dict[str, int]]:
    out_dir.mkdir(parents=True, exist_ok=True)
    elapsed = 0.0
    sizes: dict[str, int] = {}
    out_paths: list[tuple[str, Path]] = []

    for t in tracks:
        tid = t["id"]
        out_path = out_dir / f"{tid}{cdef['ext']}"
        cmd = cdef["enc_cmd"](t["wav_path"], out_path)
        t0 = time.perf_counter()
        proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        elapsed += time.perf_counter() - t0
        if proc.returncode != 0:
            err = (proc.stderr or proc.stdout).decode("utf-8", errors="replace").strip()
            raise RuntimeError(f"Encode failed ({codec_key}, {tid}, rc={proc.returncode}): {err[:400]}")
        out_paths.append((tid, out_path))

    for tid, out_path in out_paths:
        if not out_path.is_file():
            raise RuntimeError(f"Missing encoded output for {codec_key}: {out_path}")
        sizes[tid] = out_path.stat().st_size

    return elapsed, sizes


def _verify_decoded_wav(codec_key: str, track: dict, wav_path: Path) -> None:
    if not wav_path.is_file():
        raise RuntimeError(f"Missing decoded WAV for {codec_key}: {wav_path}")
    dsr, dch, dbps, dsfmt, dpcm = extract_wav_pcm(wav_path)
    expected_fmt = (
        int(track["sample_rate"]),
        int(track["channels"]),
        int(track["bits_per_sample"]),
        track.get("sample_format", "pcm"),
    )
    if (dsr, dch, dbps, dsfmt) != expected_fmt or dpcm != track["pcm"]:
        raise RuntimeError(f"BIT-EXACT PCM VERIFICATION FAILED for {codec_key} on {track['id']}")


def _run_decode_pass(
    codec_key: str,
    cdef: dict,
    tracks: list[dict],
    enc_dir: Path,
    dec_dir: Path,
    verify_bitexact: bool,
) -> float:
    dec_dir.mkdir(parents=True, exist_ok=True)
    elapsed = 0.0

    for t in tracks:
        tid = t["id"]
        in_path = enc_dir / f"{tid}{cdef['ext']}"
        out_path = dec_dir / f"{tid}_dec.wav"
        cmd = cdef["dec_cmd"](in_path, out_path)
        t0 = time.perf_counter()
        proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        elapsed += time.perf_counter() - t0
        if proc.returncode != 0:
            err = (proc.stderr or proc.stdout).decode("utf-8", errors="replace").strip()
            raise RuntimeError(f"Decode failed ({codec_key}, {tid}, rc={proc.returncode}): {err[:400]}")
        if verify_bitexact:
            _verify_decoded_wav(codec_key, t, out_path)
        out_path.unlink(missing_ok=True)

    return elapsed


def _format_ratio(val: float) -> str:
    return f"{val:.4f}x" if val < 0.10 else f"{val:.2f}x"


def _pct_diff(r1: float, r2: float) -> float:
    lo = min(r1, r2)
    if lo <= 0.0:
        return float("inf")
    return abs(r1 - r2) / lo * 100.0


def check_agreement(doc1: dict, doc2: dict, max_diff_pct: float = 5.0) -> list[str]:
    """Validate two competitor timing JSON reports agree within max_diff_pct on every ratio."""
    errors: list[str] = []
    svs: list[int] = []
    for idx, d in ((1, doc1), (2, doc2)):
        sv = d.get("schema_version", -1)
        if not isinstance(sv, int) or sv not in (1, 2):
            errors.append(f"run{idx}: schema_version ({sv!r}) not in (1, 2)")
        else:
            svs.append(sv)
        if d.get("verified_bit_exact") is not True:
            errors.append(f"run{idx}: verified_bit_exact must be true")
        if not str(d.get("commit", "")).strip():
            errors.append(f"run{idx}: missing non-empty commit SHA")

    if len(svs) == 2 and svs[0] != svs[1]:
        errors.append(f"schema_version mismatch: run1={svs[0]} vs run2={svs[1]}")
        return errors
    if len(svs) != 2:
        return errors
    codec_order, ratio_specs = specs_for_schema(svs[0])

    if doc1.get("commit") != doc2.get("commit"):
        errors.append(f"commit mismatch: run1={doc1.get('commit')!r} vs run2={doc2.get('commit')!r}")
    cpu1 = str(doc1.get("cpu_model", "")).strip()
    cpu2 = str(doc2.get("cpu_model", "")).strip()
    if not cpu1:
        errors.append("run1: missing non-empty cpu_model")
    if not cpu2:
        errors.append("run2: missing non-empty cpu_model")
    if cpu1 and cpu2 and cpu1 != cpu2:
        errors.append(f"cpu_model mismatch: run1={cpu1!r} vs run2={cpu2!r}")
    if doc1.get("manifest_sha256") != doc2.get("manifest_sha256"):
        errors.append(
            f"manifest_sha256 mismatch: run1={doc1.get('manifest_sha256')!r} vs run2={doc2.get('manifest_sha256')!r}"
        )

    c1 = doc1.get("codecs", {})
    c2 = doc2.get("codecs", {})
    for ck in codec_order:
        if ck not in c1 or ck not in c2:
            errors.append(f"missing codec entry {ck!r} (present: run1={ck in c1}, run2={ck in c2})")
            continue
        b1 = int(c1[ck].get("total_bytes", -1))
        b2 = int(c2[ck].get("total_bytes", -2))
        if b1 <= 0 or b1 != b2:
            errors.append(f"compressed byte total mismatch for {ck}: run1={b1} vs run2={b2}")

    r1_map = doc1.get("ratios", {})
    r2_map = doc2.get("ratios", {})
    for rkey, _tk, _ck, _tl, _cl in ratio_specs:
        if rkey not in r1_map or rkey not in r2_map:
            errors.append(f"missing ratio key {rkey!r} (present: run1={rkey in r1_map}, run2={rkey in r2_map})")
            continue
        for field in ("encode_ratio", "decode_ratio"):
            v1 = r1_map[rkey].get(field)
            v2 = r2_map[rkey].get(field)
            if not isinstance(v1, (int, float)) or not isinstance(v2, (int, float)) or v1 <= 0.0 or v2 <= 0.0:
                errors.append(f"invalid ratio {rkey}.{field}: run1={v1!r}, run2={v2!r}")
                continue
            diff = _pct_diff(float(v1), float(v2))
            if diff > max_diff_pct:
                errors.append(
                    f"ratio disagreement {rkey}.{field}: run1={float(v1):.6f}x vs run2={float(v2):.6f}x "
                    f"(diff={diff:.2f}% > {max_diff_pct:.2f}%)"
                )
    return errors


def render_table_markdown(doc1: dict, doc2: dict | None = None) -> str:
    """Render a ratio-only Markdown table with zero hosted-runner absolute timings."""
    _, ratio_specs = specs_for_schema(int(doc1.get("schema_version", 1)))
    runs = int(doc1["methodology"]["runs"])
    dec_rep = int(doc1["methodology"]["decode_repeats"])
    comp_enc_rep = int(doc1["methodology"].get("competitor_encode_repeats", 1))
    corpus = doc1["corpus"]
    tracks = int(doc1["tracks"])
    pcm_bytes = int(doc1["total_pcm_bytes"])
    commit_short = str(doc1.get("commit", ""))[:7] or "unknown"
    enc_desc = (
        f"`{runs}` encode runs (`{comp_enc_rep}`× averaged for fast competitors)"
        if comp_enc_rep > 1
        else f"`{runs}` encode runs"
    )

    cpu1 = str(doc1.get("cpu_model", "")).strip() or "unknown CPU"
    if doc2 is None:
        lines = [
            "| TAK-X Mode | Competitor | Encode Ratio | Decode Ratio |",
            "| :--- | :--- | ---: | ---: |",
        ]
        for rkey, _tk, _ck, tlabel, clabel in ratio_specs:
            row = doc1["ratios"][rkey]
            enc_s = _format_ratio(float(row["encode_ratio"]))
            dec_s = _format_ratio(float(row["decode_ratio"]))
            lines.append(f"| {tlabel} | {clabel} | `{enc_s}` | `{dec_s}` |")
        lines.append("")
        lines.append(
            f"> Measured on Windows x64 CI (`{cpu1}`, `{corpus}`, `{tracks}` tracks, `{pcm_bytes:,}` B PCM, "
            f"commit `{commit_short}`): rotated interleaved median of {enc_desc} and `{runs}` × `{dec_rep}` "
            f"decode passes after `1` verified warmup pass. Ratio = `competitor_median / takx_median` "
            f"(`>1.00x` means TAK-X is faster; `<1.00x` means TAK-X is slower). "
            f"FLAC encodes without `--verify`; decoded PCM is verified bit-exact separately."
        )
        return "\n".join(lines)

    cpu2 = str(doc2.get("cpu_model", "")).strip() or "unknown CPU"
    cpu_desc = f"`{cpu1}`" if cpu1 == cpu2 else f"`{cpu1}` / `{cpu2}`"
    lines = [
        "| TAK-X Mode | Competitor | Enc Ratio (Run 1 / Run 2) | Enc Diff | Dec Ratio (Run 1 / Run 2) | Dec Diff |",
        "| :--- | :--- | ---: | ---: | ---: | ---: |",
    ]
    for rkey, _tk, _ck, tlabel, clabel in ratio_specs:
        r1 = doc1["ratios"][rkey]
        r2 = doc2["ratios"][rkey]
        e1, e2 = float(r1["encode_ratio"]), float(r2["encode_ratio"])
        d1, d2 = float(r1["decode_ratio"]), float(r2["decode_ratio"])
        ed = _pct_diff(e1, e2)
        dd = _pct_diff(d1, d2)
        lines.append(
            f"| {tlabel} | {clabel} | `{_format_ratio(e1)}` / `{_format_ratio(e2)}` | `{ed:.2f}%` | "
            f"`{_format_ratio(d1)}` / `{_format_ratio(d2)}` | `{dd:.2f}%` |"
        )
    lines.append("")
    lines.append(
        f"> Measured across two Windows x64 CI runs on {cpu_desc} (commit `{commit_short}`, `{corpus}`, `{tracks}` tracks, "
        f"`{pcm_bytes:,}` B PCM): rotated interleaved median of {enc_desc} and `{runs}` × `{dec_rep}` "
        f"decode passes after `1` verified warmup pass (no hosted-runner absolute timings reported). "
        f"Ratio = `competitor_median / takx_median` (`>1.00x` means TAK-X is faster; `<1.00x` means TAK-X is slower). "
        f"FLAC encodes without `--verify` (1-thr default); Reference `Takc.exe` runs natively on Windows (`-tn1`); "
        f"decoded PCM is verified bit-exact separately."
    )
    return "\n".join(lines)


def update_readme(doc1: dict, doc2: dict, readme_path: Path) -> None:
    start_marker = "<!-- COMPETITOR_TIMING_TABLE_START -->"
    end_marker = "<!-- COMPETITOR_TIMING_TABLE_END -->"
    text = readme_path.read_text(encoding="utf-8").replace("\r\n", "\n")
    i0 = text.find(start_marker)
    i1 = text.find(end_marker)
    if i0 < 0 or i1 < 0 or i1 < i0:
        raise ValueError(f"Missing {start_marker} / {end_marker} markers in {readme_path}")
    table_md = render_table_markdown(doc1, doc2).replace("\r\n", "\n").strip()
    updated = text[: i0 + len(start_marker)] + "\n" + table_md + "\n" + text[i1:]
    readme_path.write_text(updated, encoding="utf-8", newline="\n")


def run_benchmark(args: argparse.Namespace) -> int:
    for opt_name in ("takc", "flac", "ref_takc"):
        p_val = getattr(args, opt_name)
        if not p_val or not Path(p_val).is_file():
            raise FileNotFoundError(f"Required binary missing for --{opt_name.replace('_', '-')}: {p_val}")

    takc_bin = Path(args.takc).resolve()
    flac_bin = Path(args.flac).resolve()
    ref_takc_bin = Path(args.ref_takc).resolve()
    codec_defs = _build_codec_defs(takc_bin, flac_bin, ref_takc_bin)

    tool_versions = {
        "takc": _get_version_line([str(takc_bin), "--version"]),
        "flac": _get_version_line([str(flac_bin), "--version"]),
        "ref_takc": _get_version_line([str(ref_takc_bin), "-version"]),
    }
    cpu_model = _get_cpu_model()
    print(f"[competitor-timing] cpu_model={cpu_model}", flush=True)
    print(f"[competitor-timing] tools: {tool_versions}", flush=True)

    manifest_path = Path(args.manifest).resolve()
    manifest, manifest_sha = load_manifest(manifest_path)
    validate_manifest(manifest)
    cache_dir = Path(args.cache_dir).resolve()

    work_parent = Path(args.work_dir).resolve() if args.work_dir else None
    if work_parent:
        work_parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="takx_ctiming_", dir=str(work_parent) if work_parent else None) as td_s:
        work_dir = Path(td_s)
        tracks = prepare_excerpts(manifest, cache_dir, work_dir, flac_bin=str(flac_bin))
        total_pcm = sum(int(t["pcm_bytes"]) for t in tracks)
        total_dur = sum(float(t["duration_s"]) for t in tracks)

        enc_dirs = {ck: work_dir / f"enc_{ck}" for ck in CODEC_ORDER}
        enc_times: dict[str, list[float]] = {ck: [] for ck in CODEC_ORDER}
        expected_sizes: dict[str, dict[str, int]] = {}

        # Rotate execution order across iterations so no codec consistently runs first or last.
        for r in range(args.runs):
            shift = r % len(CODEC_ORDER)
            order = CODEC_ORDER[shift:] + CODEC_ORDER[:shift]
            for ck in order:
                reps = args.competitor_encode_repeats if ck in FAST_ENCODE_CODECS else 1
                iter_total = 0.0
                for rep in range(reps):
                    keep = r == 0 and rep == 0
                    out_dir = enc_dirs[ck] if keep else (work_dir / f"enc_tmp_{ck}_r{r}_p{rep}")
                    dt, sizes = _run_encode_pass(ck, codec_defs[ck], tracks, out_dir)
                    iter_total += dt
                    if ck not in expected_sizes:
                        expected_sizes[ck] = sizes
                    elif sizes != expected_sizes[ck]:
                        raise RuntimeError(
                            f"Non-deterministic compressed sizes for {ck} on run {r + 1} repeat {rep + 1}: "
                            f"{sizes} != {expected_sizes[ck]}"
                        )
                    if not keep:
                        shutil.rmtree(out_dir, ignore_errors=True)
                enc_times[ck].append(iter_total / float(reps))
            print(f"[competitor-timing] encode iter {r + 1}/{args.runs} complete (order={order})", flush=True)

        # Un-timed warmup decode pass per codec with full bit-exact PCM verification.
        dec_scratch = work_dir / "dec_scratch"
        for ck in CODEC_ORDER:
            _run_decode_pass(ck, codec_defs[ck], tracks, enc_dirs[ck], dec_scratch / f"warm_{ck}", True)
        print(
            f"[competitor-timing] decode warmup + bit-exact PCM check complete for all {len(CODEC_ORDER)} codecs",
            flush=True,
        )

        dec_times: dict[str, list[float]] = {ck: [] for ck in CODEC_ORDER}
        for r in range(args.runs):
            shift = r % len(CODEC_ORDER)
            order = CODEC_ORDER[shift:] + CODEC_ORDER[:shift]
            verify_final = r == (args.runs - 1)
            for ck in order:
                iter_total = 0.0
                for rep in range(args.decode_repeats):
                    verify_now = verify_final and rep == (args.decode_repeats - 1)
                    iter_total += _run_decode_pass(
                        ck,
                        codec_defs[ck],
                        tracks,
                        enc_dirs[ck],
                        dec_scratch / f"{ck}_r{r}_p{rep}",
                        verify_now,
                    )
                dec_times[ck].append(iter_total / float(args.decode_repeats))
            print(f"[competitor-timing] decode iter {r + 1}/{args.runs} complete (order={order})", flush=True)

    codecs_json: dict[str, dict] = {}
    for ck in CODEC_ORDER:
        enc_med = statistics.median(enc_times[ck])
        dec_med = statistics.median(dec_times[ck])
        codecs_json[ck] = {
            "label": codec_defs[ck]["label"],
            "total_bytes": sum(expected_sizes[ck].values()),
            "per_track_bytes": expected_sizes[ck],
            "encode_median_s": round(enc_med, 6),
            "encode_runs_s": [round(x, 6) for x in enc_times[ck]],
            "decode_median_s": round(dec_med, 6),
            "decode_runs_s": [round(x, 6) for x in dec_times[ck]],
        }

    ratios_json: dict[str, dict] = {}
    for rkey, takx_k, comp_k, tlabel, clabel in RATIO_SPECS:
        t_enc = codecs_json[takx_k]["encode_median_s"]
        c_enc = codecs_json[comp_k]["encode_median_s"]
        t_dec = codecs_json[takx_k]["decode_median_s"]
        c_dec = codecs_json[comp_k]["decode_median_s"]
        enc_r = (c_enc / t_enc) if t_enc > 0.0 else 0.0
        dec_r = (c_dec / t_dec) if t_dec > 0.0 else 0.0
        ratios_json[rkey] = {
            "takx_key": takx_k,
            "competitor_key": comp_k,
            "takx_label": tlabel,
            "competitor_label": clabel,
            "encode_ratio": round(enc_r, 6),
            "decode_ratio": round(dec_r, 6),
        }
        print(
            f"[competitor-timing] {rkey}: enc={_format_ratio(enc_r)} dec={_format_ratio(dec_r)}",
            flush=True,
        )

    try:
        manifest_rel = str(manifest_path.relative_to(ROOT)).replace("\\", "/")
    except ValueError:
        manifest_rel = str(manifest_path)

    payload = {
        "schema_version": 2,
        "corpus": "public_corpus_v1",
        "manifest": manifest_rel,
        "manifest_sha256": manifest_sha,
        "tracks": len(tracks),
        "total_duration_s": round(total_dur, 3),
        "total_pcm_bytes": total_pcm,
        "commit": args.commit,
        "label": args.label,
        "platform": f"{platform.system()} {platform.machine()}",
        "cpu_model": cpu_model,
        "cpu_count": os.cpu_count() or 0,
        "verified_bit_exact": True,
        "methodology": {
            "interleaving": "rotated codec order per iteration",
            "runs": args.runs,
            "competitor_encode_repeats": args.competitor_encode_repeats,
            "decode_repeats": args.decode_repeats,
            "decode_warmup_runs": 1,
            "ratio_definition": "competitor_median_s / takx_median_s (>1.00x means TAK-X is faster)",
            "cli_flags": {ck: {"enc": codec_defs[ck]["enc_cli"], "dec": codec_defs[ck]["dec_cli"]} for ck in CODEC_ORDER},
        },
        "tool_versions": tool_versions,
        "codecs": codecs_json,
        "ratios": ratios_json,
    }

    if args.json:
        out_path = Path(args.json)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8", newline="\n")
        print(f"[competitor-timing] wrote {out_path}", flush=True)
    return 0


def _make_synthetic_doc(
    commit: str = "a" * 40,
    scale: float = 1.0,
    total_bytes_delta: int = 0,
    cpu_model: str = "AMD EPYC 7763 64-Core Processor",
    schema_version: int = 2,
) -> dict:
    codec_order, ratio_specs = specs_for_schema(schema_version)
    codecs = {}
    for idx, ck in enumerate(codec_order):
        codecs[ck] = {
            "label": ck,
            "total_bytes": 1_000_000 + idx * 10_000 + (total_bytes_delta if ck == "takx_p4m_1thr" else 0),
            "per_track_bytes": {"t0": 1_000_000},
            "encode_median_s": 1.0,
            "encode_runs_s": [1.0],
            "decode_median_s": 1.0,
            "decode_runs_s": [1.0],
        }
    ratios = {}
    for rkey, takx_k, comp_k, tlabel, clabel in ratio_specs:
        base_enc = 0.0085 if comp_k == "flac_8" else 0.0150
        base_dec = 1.15 if takx_k.endswith("_auto") else 0.55
        ratios[rkey] = {
            "takx_key": takx_k,
            "competitor_key": comp_k,
            "takx_label": tlabel,
            "competitor_label": clabel,
            "encode_ratio": round(base_enc * (scale if rkey == "takx_p4m_1thr_vs_flac_8" else 1.0), 6),
            "decode_ratio": round(base_dec, 6),
        }
    return {
        "schema_version": schema_version,
        "corpus": "public_corpus_v1",
        "manifest": "tools/public_corpus.json",
        "manifest_sha256": "0" * 64,
        "tracks": 6,
        "total_duration_s": 180.0,
        "total_pcm_bytes": 50_904_000,
        "commit": commit,
        "cpu_model": cpu_model,
        "label": "synthetic",
        "verified_bit_exact": True,
        "methodology": {"runs": 5, "decode_repeats": 3, "decode_warmup_runs": 1},
        "codecs": codecs,
        "ratios": ratios,
    }


def run_self_test() -> int:
    passed = 0
    failed = 0

    def check(label: str, ok: bool, detail: str = "") -> None:
        nonlocal passed, failed
        if ok:
            passed += 1
            print(f"  [PASS] {label}{' -> ' + detail if detail else ''}")
        else:
            failed += 1
            print(f"  [FAIL] {label}{' -> ' + detail if detail else ''}", file=sys.stderr)

    d1 = _make_synthetic_doc(schema_version=2)
    d2_ok = _make_synthetic_doc(scale=1.035, schema_version=2)
    errs = check_agreement(d1, d2_ok, 5.0)
    check("v2_agreement_within_5pct_ok", len(errs) == 0, str(errs))

    d2_drift = _make_synthetic_doc(scale=1.055, schema_version=2)
    errs = check_agreement(d1, d2_drift, 5.0)
    check("v2_agreement_5_5pct_rejected", any("disagreement" in e for e in errs), str(errs[:1]))

    d2_bytes = _make_synthetic_doc(total_bytes_delta=1, schema_version=2)
    errs = check_agreement(d1, d2_bytes, 5.0)
    check("v2_agreement_byte_mismatch_rejected", any("byte total mismatch" in e for e in errs), str(errs[:1]))

    d2_commit = _make_synthetic_doc(commit="b" * 40, schema_version=2)
    errs = check_agreement(d1, d2_commit, 5.0)
    check("v2_agreement_commit_mismatch_rejected", any("commit mismatch" in e for e in errs), str(errs[:1]))

    d2_cpu = _make_synthetic_doc(cpu_model="INTEL(R) XEON(R) PLATINUM 8573C", schema_version=2)
    errs = check_agreement(d1, d2_cpu, 5.0)
    check("v2_agreement_cpu_model_mismatch_rejected", any("cpu_model mismatch" in e for e in errs), str(errs[:1]))

    d2_unver = _make_synthetic_doc(schema_version=2)
    d2_unver["verified_bit_exact"] = False
    errs = check_agreement(d1, d2_unver, 5.0)
    check("v2_agreement_unverified_rejected", any("verified_bit_exact" in e for e in errs), str(errs[:1]))

    for missing_key in (
        "takx_p0_1thr_vs_flac_8",
        "takx_p2_auto_vs_ref_tak_p2",
        "takx_p4m_auto_vs_ref_tak_p4m",
    ):
        d2_miss = _make_synthetic_doc(schema_version=2)
        del d2_miss["ratios"][missing_key]
        errs = check_agreement(d1, d2_miss, 5.0)
        check(
            f"v2_missing_{missing_key}_rejected",
            any("missing ratio key" in e for e in errs),
            str(errs[:1]),
        )

    v1_a = _make_synthetic_doc(schema_version=1)
    v1_b = _make_synthetic_doc(scale=1.02, schema_version=1)
    errs = check_agreement(v1_a, v1_b, 5.0)
    check("v1_legacy_agreement_ok", len(errs) == 0, str(errs))

    errs = check_agreement(v1_a, d1, 5.0)
    check("schema_version_mismatch_rejected", any("schema_version mismatch" in e for e in errs), str(errs[:1]))

    md_single = render_table_markdown(d1)
    md_pair = render_table_markdown(d1, d2_ok)
    md_v1 = render_table_markdown(v1_a, v1_b)
    abs_time_re = re.compile(r"\b\d+(?:\.\d+)?\s*(?:ms|s|sec|secs|seconds|min|mins|minutes)\b", re.IGNORECASE)
    check(
        "render_table_no_abs_times",
        not abs_time_re.search(md_single) and not abs_time_re.search(md_pair) and not abs_time_re.search(md_v1),
        "clean ratio-only Markdown",
    )
    check(
        "render_table_names_cpu",
        "AMD EPYC 7763 64-Core Processor" in md_single and "AMD EPYC 7763 64-Core Processor" in md_pair,
        "cpu_model present in single and pair footnotes",
    )
    check(
        "render_table_v2_has_all_presets",
        all(p in md_pair for p in ("`-p0`", "`-p2`", "`-p4m`"))
        and len([ln for ln in md_pair.splitlines() if ln.startswith("| TAK-X `-")]) == 12,
        "12 rows covering -p0, -p2, -p4m",
    )
    check(
        "render_table_v1_has_4_rows",
        len([ln for ln in md_v1.splitlines() if ln.startswith("| TAK-X `-")]) == 4,
        "4 legacy v1 rows preserved",
    )

    print(f"SUMMARY [bench_competitor_timing_self_test]: PASS={passed}, FAIL={failed}, TOTAL={passed + failed}")
    return 0 if failed == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--manifest", default=str(DEFAULT_MANIFEST), help="Public corpus v1 manifest JSON")
    ap.add_argument("--cache-dir", default="bench_corpus_cache", help="Directory for cached source FLACs")
    ap.add_argument("--work-dir", default="", help="Optional parent directory for temporary WAV/encoded files")
    ap.add_argument("--takc", help="Path to built takc.exe")
    ap.add_argument("--flac", help="Path to pinned reference flac.exe 1.5.0")
    ap.add_argument("--ref-takc", help="Path to pinned native Reference Takc.exe 2.3.3")
    ap.add_argument("--runs", type=int, default=5, help="Rotated interleaved iterations per codec (default: 5)")
    ap.add_argument(
        "--competitor-encode-repeats",
        type=int,
        default=3,
        help="Encode passes averaged per iteration for fast competitors flac_8/ref_tak_p4m (default: 3)",
    )
    ap.add_argument("--decode-repeats", type=int, default=3, help="Decode passes averaged per iteration (default: 3)")
    ap.add_argument("--commit", default="", help="Git commit SHA recorded in output JSON")
    ap.add_argument("--label", default="", help="Display label recorded in output JSON")
    ap.add_argument("--json", help="Output JSON path")
    ap.add_argument("--render-table", nargs="+", metavar="JSON", help="Render ratio-only Markdown table from 1 or 2 JSONs")
    ap.add_argument("--update-readme", nargs=3, metavar=("JSON1", "JSON2", "README"), help="Update README markers")
    ap.add_argument("--check-agreement", nargs=2, metavar=("JSON1", "JSON2"), help="Assert two runs agree within max diff")
    ap.add_argument("--max-diff-pct", type=float, default=5.0, help="Maximum allowed ratio diff percent (default: 5.0)")
    ap.add_argument("--self-test", action="store_true", help="Run self-tests for agreement check and Markdown renderer")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    if args.render_table:
        if len(args.render_table) not in (1, 2):
            ap.error("--render-table accepts 1 or 2 JSON paths")
        d1 = json.loads(Path(args.render_table[0]).read_text(encoding="utf-8"))
        d2 = json.loads(Path(args.render_table[1]).read_text(encoding="utf-8")) if len(args.render_table) == 2 else None
        print(render_table_markdown(d1, d2))
        return 0

    if args.update_readme:
        d1 = json.loads(Path(args.update_readme[0]).read_text(encoding="utf-8"))
        d2 = json.loads(Path(args.update_readme[1]).read_text(encoding="utf-8"))
        errs = check_agreement(d1, d2, args.max_diff_pct)
        if errs:
            print("FAIL [competitor-timing agreement before README update]:", file=sys.stderr)
            for e in errs:
                print(f"  - {e}", file=sys.stderr)
            return 1
        update_readme(d1, d2, Path(args.update_readme[2]))
        print(f"Updated {args.update_readme[2]}")
        return 0

    if args.check_agreement:
        d1 = json.loads(Path(args.check_agreement[0]).read_text(encoding="utf-8"))
        d2 = json.loads(Path(args.check_agreement[1]).read_text(encoding="utf-8"))
        errs = check_agreement(d1, d2, args.max_diff_pct)
        if errs:
            print(f"FAIL [competitor-timing agreement]: {len(errs)} issue(s):", file=sys.stderr)
            for e in errs:
                print(f"  - {e}", file=sys.stderr)
            return 1
        max_seen = 0.0
        _, ratio_specs = specs_for_schema(int(d1["schema_version"]))
        for rkey, _tk, _ck, _tl, _cl in ratio_specs:
            for field in ("encode_ratio", "decode_ratio"):
                diff = _pct_diff(float(d1["ratios"][rkey][field]), float(d2["ratios"][rkey][field]))
                max_seen = max(max_seen, diff)
                print(
                    f"  {rkey}.{field}: run1={float(d1['ratios'][rkey][field]):.6f}x "
                    f"run2={float(d2['ratios'][rkey][field]):.6f}x diff={diff:.2f}%"
                )
        print(f"PASS [competitor-timing agreement]: max_diff={max_seen:.2f}% <= {args.max_diff_pct:.2f}%")
        return 0

    if args.runs < 1 or args.decode_repeats < 1 or args.competitor_encode_repeats < 1:
        ap.error("--runs, --decode-repeats, and --competitor-encode-repeats must be >= 1")
    return run_benchmark(args)


if __name__ == "__main__":
    raise SystemExit(main())
