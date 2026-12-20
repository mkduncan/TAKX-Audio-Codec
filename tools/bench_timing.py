#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Interleaved median-of-N encode/decode speed ratio benchmark for TAKX Audio Codec.

Measures wall-clock speed ratios between a baseline `takc` binary (e.g. the
last release) and a candidate `takc` binary on Public Corpus v1 using AB/BA
interleaved iterations per preset, verifying deterministic encoded sizes and
bit-exact decoded WAV SHA-256 checksums.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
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
VALID_PRESETS = ("p0", "p1", "p2", "p3", "p4", "p4m")


def get_cpu_model() -> str:
    if sys.platform.startswith("linux"):
        try:
            for line in Path("/proc/cpuinfo").read_text(encoding="utf-8", errors="replace").splitlines():
                if line.lower().startswith("model name"):
                    parts = line.split(":", 1)
                    if len(parts) == 2 and parts[1].strip():
                        return parts[1].strip()
        except OSError:
            pass
    elif os.name == "nt":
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
    elif sys.platform == "darwin":
        try:
            proc = subprocess.run(
                ["sysctl", "-n", "machdep.cpu.brand_string"],
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                text=True,
                timeout=10,
            )
            if proc.returncode == 0 and proc.stdout.strip():
                return proc.stdout.strip().splitlines()[0].strip()
        except Exception:
            pass
    return platform.processor() or platform.machine() or "unknown"


def check_self_ratios(doc: dict, min_ratio: float = 0.97, max_ratio: float = 1.03) -> list[str]:
    """Validate every preset encode/decode ratio lies within [min_ratio, max_ratio] with 0 B delta."""
    errors: list[str] = []
    if not str(doc.get("cpu_model", "")).strip():
        errors.append("missing non-empty cpu_model")
    presets = doc.get("presets", [])
    if not presets:
        errors.append("presets list is empty")
        return errors
    for row in presets:
        pname = row.get("preset", "?")
        delta = row.get("delta_bytes")
        if delta != 0:
            errors.append(f"-{pname}: delta_bytes={delta!r} != 0 in self-check mode")
        for field in ("encode_ratio", "decode_ratio"):
            val = row.get(field)
            if not isinstance(val, (int, float)):
                errors.append(f"-{pname}.{field}: invalid ratio {val!r}")
            elif float(val) < min_ratio or float(val) > max_ratio:
                errors.append(
                    f"-{pname}.{field}: {float(val):.4f}x outside [{min_ratio:.2f}x, {max_ratio:.2f}x]"
                )
    return errors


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

    cpu = get_cpu_model()
    check("cpu_model_non_empty", bool(cpu and cpu.strip()), cpu)

    ok_doc = {
        "cpu_model": "Test CPU",
        "presets": [
            {"preset": "p0", "delta_bytes": 0, "encode_ratio": 1.00, "decode_ratio": 0.99},
            {"preset": "p4m", "delta_bytes": 0, "encode_ratio": 1.03, "decode_ratio": 0.97},
        ],
    }
    check("self_check_in_range_passes", check_self_ratios(ok_doc) == [], "0 errors")

    bad_dec = {
        "cpu_model": "Test CPU",
        "presets": [{"preset": "p2", "delta_bytes": 0, "encode_ratio": 1.00, "decode_ratio": 0.92}],
    }
    errs = check_self_ratios(bad_dec)
    check("self_check_low_decode_fails", any("p2.decode_ratio" in e for e in errs), str(errs[:1]))

    bad_enc = {
        "cpu_model": "Test CPU",
        "presets": [{"preset": "p4m", "delta_bytes": 0, "encode_ratio": 1.05, "decode_ratio": 1.00}],
    }
    errs = check_self_ratios(bad_enc)
    check("self_check_high_encode_fails", any("p4m.encode_ratio" in e for e in errs), str(errs[:1]))

    bad_delta = {
        "cpu_model": "Test CPU",
        "presets": [{"preset": "p1", "delta_bytes": 12, "encode_ratio": 1.00, "decode_ratio": 1.00}],
    }
    errs = check_self_ratios(bad_delta)
    check("self_check_nonzero_delta_fails", any("delta_bytes" in e for e in errs), str(errs[:1]))

    no_cpu = {
        "cpu_model": "",
        "presets": [{"preset": "p0", "delta_bytes": 0, "encode_ratio": 1.00, "decode_ratio": 1.00}],
    }
    errs = check_self_ratios(no_cpu)
    check("self_check_missing_cpu_fails", any("cpu_model" in e for e in errs), str(errs[:1]))

    print(f"SUMMARY [bench_timing_self_test]: PASS={passed}, FAIL={failed}, TOTAL={passed + failed}")
    return 0 if failed == 0 else 1


def get_takc_version(takc_bin: Path) -> str:
    proc = subprocess.run([str(takc_bin), "--version"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    for line in proc.stdout.splitlines():
        s = line.strip()
        if s:
            return s
    return "unknown"


def _run_single_encode(takc_bin: Path, track: dict, out_path: Path, preset: str, threads: int) -> tuple[float, int]:
    out_path.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        str(takc_bin),
        "-e",
        "-x",
        f"-{preset}",
        f"-tn{threads}",
        "-overwrite",
        "-q",
        str(track["wav_path"]),
        str(out_path),
    ]
    t0 = time.perf_counter()
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    elapsed = time.perf_counter() - t0
    if proc.returncode != 0:
        err = (proc.stderr or proc.stdout).decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"Encode failed ({takc_bin}, -{preset}, {track['id']}, rc={proc.returncode}): {err[:400]}")
    if not out_path.is_file():
        raise RuntimeError(f"Missing encoded output: {out_path}")
    return elapsed, out_path.stat().st_size


def _run_single_decode(
    takc_bin: Path,
    track: dict,
    in_path: Path,
    out_path: Path,
    threads: int,
    verify_bitexact: bool,
    remove_outputs: bool,
) -> float:
    out_path.parent.mkdir(parents=True, exist_ok=True)
    cmd = [str(takc_bin), "-d", f"-tn{threads}", "-overwrite", "-q", str(in_path), str(out_path)]
    t0 = time.perf_counter()
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    elapsed = time.perf_counter() - t0
    if proc.returncode != 0:
        err = (proc.stderr or proc.stdout).decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"Decode failed ({takc_bin}, {track['id']}, rc={proc.returncode}): {err[:400]}")
    if not out_path.is_file():
        raise RuntimeError(f"Missing decoded WAV: {out_path}")
    if out_path.stat().st_size != int(track["excerpt_wav_bytes"]):
        raise RuntimeError(
            f"Decoded WAV byte count mismatch for {track['id']}: {out_path.stat().st_size} != {track['excerpt_wav_bytes']}"
        )
    if verify_bitexact:
        if track.get("excerpt_wav_sha256"):
            actual_sha = sha256_file(out_path)
            if actual_sha != track["excerpt_wav_sha256"]:
                raise RuntimeError(
                    f"BIT-EXACT WAV SHA-256 MISMATCH for {track['id']} ({takc_bin}): "
                    f"{actual_sha} != {track['excerpt_wav_sha256']}"
                )
        dsr, dch, dbps, dsfmt, dpcm = extract_wav_pcm(out_path)
        if (dsr, dch, dbps, dsfmt) != (
            int(track["sample_rate"]),
            int(track["channels"]),
            int(track["bits_per_sample"]),
            track.get("sample_format", "pcm"),
        ) or dpcm != track["pcm"]:
            raise RuntimeError(f"BIT-EXACT PCM VERIFICATION FAILED for {track['id']} ({takc_bin})")
    if remove_outputs:
        out_path.unlink(missing_ok=True)
    return elapsed


def measure_preset(
    preset: str,
    tracks: list[dict],
    base_takc: Path,
    cand_takc: Path,
    work_dir: Path,
    runs: int,
    threads: int,
    decode_repeats: int = 5,
    fast_encode_repeats: int = 3,
) -> dict:
    pdir = work_dir / f"preset_{preset}"
    base_enc_dir = pdir / "base_enc"
    cand_enc_dir = pdir / "cand_enc"
    scratch_enc = pdir / "scratch_enc"
    scratch_dec = pdir / "scratch_dec"

    enc_rep = fast_encode_repeats if preset == "p0" else 1
    if preset == "p0":
        # One untimed encode warmup per side/track for sub-second presets.
        for side, bin_path in (("baseline", base_takc), ("candidate", cand_takc)):
            for t in tracks:
                wp = scratch_enc / f"warm_{side}_{t['id']}.takx"
                _run_single_encode(bin_path, t, wp, preset, threads)
                wp.unlink(missing_ok=True)

    enc_times: dict[str, list[float]] = {"baseline": [], "candidate": []}
    expected_sizes: dict[str, dict[str, int]] = {"baseline": {}, "candidate": {}}

    for r in range(runs):
        iter_t = {"baseline": 0.0, "candidate": 0.0}
        for idx, t in enumerate(tracks):
            tid = t["id"]
            order = (
                [("baseline", base_takc, base_enc_dir), ("candidate", cand_takc, cand_enc_dir)]
                if ((r + idx) % 2 == 0)
                else [("candidate", cand_takc, cand_enc_dir), ("baseline", base_takc, base_enc_dir)]
            )
            for side, bin_path, keep_dir in order:
                sum_dt = 0.0
                for rep in range(enc_rep):
                    keep = (r == 0 and rep == 0) or not (keep_dir / f"{tid}.takx").is_file()
                    out_path = (keep_dir / f"{tid}.takx") if keep else (scratch_enc / f"{side}_{tid}.takx")
                    dt, sz = _run_single_encode(bin_path, t, out_path, preset, threads)
                    sum_dt += dt
                    prev = expected_sizes[side].get(tid)
                    if prev is None:
                        expected_sizes[side][tid] = sz
                    elif sz != prev:
                        raise RuntimeError(
                            f"Non-deterministic encoded byte sizes for {side} -{preset} {tid} on run {r + 1}: "
                            f"{sz} != {prev}"
                        )
                    if not keep:
                        out_path.unlink(missing_ok=True)
                iter_t[side] += sum_dt / float(enc_rep)
        enc_times["baseline"].append(iter_t["baseline"])
        enc_times["candidate"].append(iter_t["candidate"])

    # One un-timed warmup pass per side/track with full bit-exact WAV SHA-256 verification.
    for side, bin_path, enc_dir in (
        ("baseline", base_takc, base_enc_dir),
        ("candidate", cand_takc, cand_enc_dir),
    ):
        for t in tracks:
            tid = t["id"]
            _run_single_decode(
                bin_path, t, enc_dir / f"{tid}.takx", scratch_dec / f"warm_{side}_{tid}.wav", threads, True, True
            )

    dec_times: dict[str, list[float]] = {"baseline": [], "candidate": []}
    for r in range(runs):
        iter_t = {"baseline": 0.0, "candidate": 0.0}
        verify_final = r == (runs - 1)
        for idx, t in enumerate(tracks):
            tid = t["id"]
            order = (
                [("baseline", base_takc, base_enc_dir), ("candidate", cand_takc, cand_enc_dir)]
                if ((r + idx) % 2 == 0)
                else [("candidate", cand_takc, cand_enc_dir), ("baseline", base_takc, base_enc_dir)]
            )
            for side, bin_path, enc_dir in order:
                sum_dt = 0.0
                for rep in range(decode_repeats):
                    sum_dt += _run_single_decode(
                        bin_path,
                        t,
                        enc_dir / f"{tid}.takx",
                        scratch_dec / f"{side}_{tid}_r{r}_{rep}.wav",
                        threads,
                        verify_final and rep == 0,
                        True,
                    )
                iter_t[side] += sum_dt / float(decode_repeats)
        dec_times["baseline"].append(iter_t["baseline"])
        dec_times["candidate"].append(iter_t["candidate"])

    shutil.rmtree(pdir, ignore_errors=True)

    base_bytes = sum(expected_sizes["baseline"].values())
    cand_bytes = sum(expected_sizes["candidate"].values())
    base_enc_med = statistics.median(enc_times["baseline"])
    cand_enc_med = statistics.median(enc_times["candidate"])
    base_dec_med = statistics.median(dec_times["baseline"])
    cand_dec_med = statistics.median(dec_times["candidate"])
    enc_ratio = (base_enc_med / cand_enc_med) if cand_enc_med > 0.0 else 0.0
    dec_ratio = (base_dec_med / cand_dec_med) if cand_dec_med > 0.0 else 0.0

    print(
        f"[timing] -{preset}: enc_ratio={enc_ratio:.3f}x dec_ratio={dec_ratio:.3f}x "
        f"bytes={base_bytes:,}->{cand_bytes:,} ({cand_bytes - base_bytes:+d} B)",
        flush=True,
    )

    return {
        "preset": preset,
        "baseline_bytes": base_bytes,
        "candidate_bytes": cand_bytes,
        "delta_bytes": cand_bytes - base_bytes,
        "encode_ratio": round(enc_ratio, 4),
        "decode_ratio": round(dec_ratio, 4),
        "baseline_encode_median_s": round(base_enc_med, 6),
        "candidate_encode_median_s": round(cand_enc_med, 6),
        "baseline_encode_runs_s": [round(x, 6) for x in enc_times["baseline"]],
        "candidate_encode_runs_s": [round(x, 6) for x in enc_times["candidate"]],
        "baseline_decode_median_s": round(base_dec_med, 6),
        "candidate_decode_median_s": round(cand_dec_med, 6),
        "baseline_decode_runs_s": [round(x, 6) for x in dec_times["baseline"]],
        "candidate_decode_runs_s": [round(x, 6) for x in dec_times["candidate"]],
    }


def render_table_markdown(doc: dict) -> str:
    base_label = doc["baseline"]["label"]
    cand_label = doc["candidate"]["label"]
    runs = int(doc["methodology"]["runs"])
    threads = int(doc["methodology"]["threads"])
    lines = [
        f"| Preset | `{base_label}` Size (B) | `{cand_label}` Size (B) | Delta (B) | Encode Speed Ratio | Decode Speed Ratio |",
        "| :--- | ---: | ---: | ---: | ---: | ---: |",
    ]
    for r in doc["presets"]:
        delta = int(r["delta_bytes"])
        delta_s = "`0`" if delta == 0 else f"`{delta:+,}`"
        lines.append(
            f"| `-{r['preset']}` | `{int(r['baseline_bytes']):,}` | `{int(r['candidate_bytes']):,}` | "
            f"{delta_s} | `{float(r['encode_ratio']):.2f}x` | `{float(r['decode_ratio']):.2f}x` |"
        )
    thr_desc = "-tn0 (auto)" if threads == 0 else f"-tn{threads}"
    cpu_model = str(doc.get("cpu_model", "")).strip()
    cpu_note = f", CPU: `{cpu_model}`" if cpu_model else ""
    dec_rep = int(doc["methodology"].get("decode_repeats", 1))
    dec_note = f" ({dec_rep}× averaged decode passes per track)" if dec_rep > 1 else ""
    lines.append("")
    lines.append(
        f"> Measured in one CI job (`{doc['corpus']}`, `{int(doc['tracks'])}` tracks, "
        f"`{int(doc['total_pcm_bytes']):,}` B PCM, `{thr_desc}`{cpu_note}): per-track AB/BA interleaved median of {runs} runs"
        f"{dec_note} (ratio = `baseline_median / candidate_median`; `>1.00x` means `{cand_label}` is faster)."
    )
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description="Measure AB/BA interleaved encode/decode speed ratios for TAK-X.")
    parser.add_argument("--manifest", default=str(DEFAULT_MANIFEST), help="Path to public corpus JSON manifest")
    parser.add_argument("--cache-dir", default="bench_corpus_cache", help="Directory for cached source files")
    parser.add_argument("--baseline-takc", help="Path to baseline takc binary")
    parser.add_argument("--candidate-takc", help="Path to candidate takc binary")
    parser.add_argument("--baseline-label", default="baseline", help="Display label for baseline binary")
    parser.add_argument("--candidate-label", default="candidate", help="Display label for candidate binary")
    parser.add_argument("--baseline-commit", default="", help="Git commit SHA of baseline binary")
    parser.add_argument("--candidate-commit", default="", help="Git commit SHA of candidate binary")
    parser.add_argument("--presets", default="p0,p1,p2,p3,p4,p4m", help="Comma-separated TAK-X presets")
    parser.add_argument("--runs", type=int, default=5, help="Interleaved runs per side and preset (default: 5)")
    parser.add_argument("--decode-repeats", type=int, default=5, help="Decode passes averaged per track per iteration (default: 5)")
    parser.add_argument("--fast-encode-repeats", type=int, default=3, help="Encode passes averaged per track for -p0 (default: 3)")
    parser.add_argument("--threads", type=int, default=0, help="Thread flag -tn# (default: 0 = auto)")
    parser.add_argument("--smoke-wav", help="Optional single local WAV path for quick local smoke testing")
    parser.add_argument("--json", help="Output JSON path")
    parser.add_argument("--render-table", help="Render ratio-only Markdown table from timing JSON and exit")
    parser.add_argument("--self-check", action="store_true", help="Fail unless every ratio is within [0.97, 1.03] and delta_bytes == 0")
    parser.add_argument("--self-check-min", type=float, default=0.97, help="Lower bound for --self-check (default: 0.97)")
    parser.add_argument("--self-check-max", type=float, default=1.03, help="Upper bound for --self-check (default: 1.03)")
    parser.add_argument("--self-test", action="store_true", help="Run self-tests for self-check validation and exit")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()

    if args.render_table:
        doc = json.loads(Path(args.render_table).read_text(encoding="utf-8"))
        print(render_table_markdown(doc))
        return 0

    if not args.baseline_takc or not args.candidate_takc:
        parser.error("--baseline-takc and --candidate-takc are required unless --render-table is set")
    if args.runs < 1:
        parser.error("--runs must be >= 1")
    if args.decode_repeats < 1 or args.fast_encode_repeats < 1:
        parser.error("--decode-repeats and --fast-encode-repeats must be >= 1")
    if args.threads < 0:
        parser.error("--threads must be >= 0")

    presets = [p.strip() for p in args.presets.split(",") if p.strip()]
    if not presets or any(p not in VALID_PRESETS for p in presets):
        raise ValueError(f"Invalid presets {presets!r}; expected subset of {VALID_PRESETS}")

    base_takc = Path(args.baseline_takc).resolve()
    cand_takc = Path(args.candidate_takc).resolve()
    for p in (base_takc, cand_takc):
        if not p.is_file():
            raise FileNotFoundError(f"takc binary not found: {p}")

    base_ver = get_takc_version(base_takc)
    cand_ver = get_takc_version(cand_takc)
    cpu_model = get_cpu_model()
    print(f"[timing] cpu_model={cpu_model}", flush=True)
    print(f"[timing] baseline={args.baseline_label} ({base_ver}) vs candidate={args.candidate_label} ({cand_ver})", flush=True)

    with tempfile.TemporaryDirectory(prefix="takx_timing_") as td_s:
        work_dir = Path(td_s)
        if args.smoke_wav:
            wav_path = Path(args.smoke_wav).resolve()
            sr, ch, bps, sfmt, pcm = extract_wav_pcm(wav_path)
            tracks = [
                {
                    "id": wav_path.stem,
                    "sample_rate": sr,
                    "channels": ch,
                    "bits_per_sample": bps,
                    "sample_format": sfmt,
                    "duration_s": len(pcm) / float(sr * ch * (bps // 8)),
                    "pcm_bytes": len(pcm),
                    "excerpt_wav_bytes": wav_path.stat().st_size,
                    "excerpt_wav_sha256": sha256_file(wav_path),
                    "wav_path": wav_path,
                    "pcm": pcm,
                }
            ]
            corpus_name = "smoke_single_wav"
            manifest_rel = wav_path.name
            manifest_sha = sha256_file(wav_path)
        else:
            manifest_path = Path(args.manifest).resolve()
            manifest, manifest_sha = load_manifest(manifest_path)
            validate_manifest(manifest)
            cache_dir = Path(args.cache_dir).resolve()
            tracks = prepare_excerpts(manifest, cache_dir, work_dir, flac_bin=None)
            corpus_name = "public_corpus_v1"
            try:
                manifest_rel = str(manifest_path.relative_to(ROOT)).replace("\\", "/")
            except ValueError:
                manifest_rel = str(manifest_path)

        total_pcm = sum(int(t["pcm_bytes"]) for t in tracks)
        total_dur = sum(float(t["duration_s"]) for t in tracks)
        results = [
            measure_preset(
                preset,
                tracks,
                base_takc,
                cand_takc,
                work_dir,
                args.runs,
                args.threads,
                decode_repeats=args.decode_repeats,
                fast_encode_repeats=args.fast_encode_repeats,
            )
            for preset in presets
        ]

    payload = {
        "schema_version": 1,
        "cpu_model": cpu_model,
        "corpus": corpus_name,
        "manifest": manifest_rel,
        "manifest_sha256": manifest_sha,
        "tracks": len(tracks),
        "total_duration_s": round(total_dur, 3),
        "total_pcm_bytes": total_pcm,
        "baseline": {
            "label": args.baseline_label,
            "commit": args.baseline_commit,
            "version": base_ver,
        },
        "candidate": {
            "label": args.candidate_label,
            "commit": args.candidate_commit,
            "version": cand_ver,
        },
        "methodology": {
            "interleaving": "per-track AB/BA per iteration",
            "runs": args.runs,
            "decode_repeats": args.decode_repeats,
            "fast_encode_repeats": args.fast_encode_repeats,
            "decode_warmup_runs": 1,
            "threads": args.threads,
            "ratio_definition": "baseline_median_s / candidate_median_s (>1.00x means candidate is faster)",
        },
        "presets": results,
    }

    if args.json:
        out_p = Path(args.json)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8", newline="\n")

    print("", flush=True)
    print(render_table_markdown(payload), flush=True)
    if args.self_check:
        errs = check_self_ratios(payload, args.self_check_min, args.self_check_max)
        if errs:
            print(f"FAIL [timing self-check]: {len(errs)} violation(s):", file=sys.stderr)
            for e in errs:
                print(f"  - {e}", file=sys.stderr)
            return 1
        print(
            f"PASS [timing self-check]: all {len(results)} preset(s) within "
            f"[{args.self_check_min:.2f}x, {args.self_check_max:.2f}x] with 0 B delta",
            flush=True,
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
