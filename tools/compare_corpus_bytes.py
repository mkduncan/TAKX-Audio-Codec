#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Byte-exact encoded output comparison across public corpora between two takc binaries.

Encodes every track of a pinned public corpus manifest at every requested preset
with both a baseline `takc` (e.g. published `v2.11.1`) and a candidate `takc`
(e.g. `main`), compares byte lengths and SHA-256 digests of every pair, verifies
the candidate decodes bit-exact PCM, writes a JSON report, and exits non-zero if
any pair differs.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from bench_public import extract_wav_pcm, load_manifest, prepare_excerpts, sha256_file, validate_manifest

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_PRESETS = "p0,p1,p2,p2e,p3,p4,p4m"
DEFAULT_COMPAT_PRESETS = "p2,p4m"


def get_takc_version(takc_bin: Path) -> str:
    proc = subprocess.run([str(takc_bin), "--version"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    for line in proc.stdout.splitlines():
        s = line.strip()
        if s:
            return s
    return "unknown"


def compare_bytes_pair(
    track_id: str,
    mode: str,
    preset: str,
    base_bytes: bytes,
    cand_bytes: bytes,
) -> dict:
    base_sha = hashlib.sha256(base_bytes).hexdigest()
    cand_sha = hashlib.sha256(cand_bytes).hexdigest()
    equal = len(base_bytes) == len(cand_bytes) and base_sha == cand_sha
    return {
        "track_id": track_id,
        "mode": mode,
        "preset": preset,
        "baseline_bytes": len(base_bytes),
        "candidate_bytes": len(cand_bytes),
        "baseline_sha256": base_sha,
        "candidate_sha256": cand_sha,
        "equal": equal,
    }


def _run_checked(cmd: list[str], label: str) -> None:
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if proc.returncode != 0:
        err = (proc.stderr or proc.stdout).decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"{label} failed (rc={proc.returncode}): {' '.join(cmd)}\n{err[:500]}")


def _verify_decode_bit_exact(cand_takc: Path, enc_path: Path, dec_wav: Path, track: dict, label: str) -> None:
    _run_checked([str(cand_takc), "-d", "-overwrite", "-q", str(enc_path), str(dec_wav)], f"decode {label}")
    if not dec_wav.is_file():
        raise RuntimeError(f"Missing decoded WAV for {label}: {dec_wav}")
    dsr, dch, dbps, dsfmt, dpcm = extract_wav_pcm(dec_wav)
    expected = (
        int(track["sample_rate"]),
        int(track["channels"]),
        int(track["bits_per_sample"]),
        track.get("sample_format", "pcm"),
    )
    if (dsr, dch, dbps, dsfmt) != expected or dpcm != track["pcm"]:
        raise RuntimeError(f"BIT-EXACT PCM VERIFICATION FAILED for {label}")


def _compare_file_pair(
    track_id: str,
    mode: str,
    preset: str,
    base_out: Path,
    cand_out: Path,
) -> dict:
    base_sz = base_out.stat().st_size
    cand_sz = cand_out.stat().st_size
    base_sha = sha256_file(base_out)
    cand_sha = sha256_file(cand_out)
    equal = base_sz == cand_sz and base_sha == cand_sha
    return {
        "track_id": track_id,
        "mode": mode,
        "preset": preset,
        "baseline_bytes": base_sz,
        "candidate_bytes": cand_sz,
        "baseline_sha256": base_sha,
        "candidate_sha256": cand_sha,
        "equal": equal,
    }


def render_summary_markdown(doc: dict) -> str:
    lines = [
        f"## Byte-Exact Corpus Compare (`{doc['corpus']}`)",
        "",
        f"- **Baseline:** `{doc['baseline']['label']}` (`{doc['baseline']['version']}`, `takc` SHA-256 `{doc['baseline']['takc_sha256'][:12]}...`)",
        f"- **Candidate:** `{doc['candidate']['commit'][:7]}` (main `{doc['candidate']['main_commit'][:7]}`, `{doc['candidate']['version']}`, `takc` SHA-256 `{doc['candidate']['takc_sha256'][:12]}...`)",
        f"- **Result:** `{doc['equal_pairs']}/{doc['total_pairs']}` equal (`diffs={doc['diff_count']}`, `all_equal={doc['all_equal']}`)",
        "",
        "| Mode | Preset | Equal | Total | Diffs |",
        "| :--- | :--- | ---: | ---: | ---: |",
    ]
    buckets: dict[tuple[str, str], list[dict]] = {}
    for p in doc.get("pairs", []):
        buckets.setdefault((p["mode"], p["preset"]), []).append(p)
    for (mode, preset), items in buckets.items():
        eq = sum(1 for x in items if x["equal"])
        lines.append(f"| `{mode}` | `-{preset}` | `{eq}` | `{len(items)}` | `{len(items) - eq}` |")
    diffs = doc.get("diffs", [])
    if diffs:
        lines.extend([
            "",
            "### Differences",
            "",
            "| Track | Mode | Preset | Baseline (B) | Candidate (B) | Baseline SHA-256 | Candidate SHA-256 |",
            "| :--- | :--- | :--- | ---: | ---: | :--- | :--- |",
        ])
        for d in diffs:
            lines.append(
                f"| `{d['track_id']}` | `{d['mode']}` | `-{d['preset']}` | "
                f"`{d['baseline_bytes']:,}` | `{d['candidate_bytes']:,}` | "
                f"`{d['baseline_sha256'][:16]}...` | `{d['candidate_sha256'][:16]}...` |"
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

    a = b"TAKX_FRAME_PAYLOAD_0123456789ABCDEF"
    same = compare_bytes_pair("t0", "takx", "p2", a, a)
    check(
        "identical_bytes_equal",
        same["equal"] is True and same["baseline_bytes"] == same["candidate_bytes"],
        f"equal={same['equal']} sha={same['baseline_sha256'][:12]}",
    )

    flipped = a[:-1] + bytes([a[-1] ^ 0x01])
    eq_len_diff = compare_bytes_pair("t0", "takx", "p2", a, flipped)
    check(
        "equal_length_one_byte_flip_detected",
        eq_len_diff["equal"] is False
        and eq_len_diff["baseline_bytes"] == eq_len_diff["candidate_bytes"]
        and eq_len_diff["baseline_sha256"] != eq_len_diff["candidate_sha256"],
        f"bytes={eq_len_diff['baseline_bytes']}=={eq_len_diff['candidate_bytes']} equal={eq_len_diff['equal']}",
    )

    diff_len = compare_bytes_pair("t0", "takx", "p2", a, a + b"\x00")
    check(
        "different_length_detected",
        diff_len["equal"] is False and diff_len["baseline_bytes"] != diff_len["candidate_bytes"],
        f"bytes={diff_len['baseline_bytes']}!={diff_len['candidate_bytes']} equal={diff_len['equal']}",
    )

    print(f"SUMMARY [compare_corpus_bytes_self_test]: PASS={passed}, FAIL={failed}, TOTAL={passed + failed}")
    return 0 if failed == 0 else 1


def main() -> int:
    parser = argparse.ArgumentParser(description="Compare encoded corpus bytes (SHA-256) between two takc binaries.")
    parser.add_argument("--manifest", help="Path to public corpus JSON manifest")
    parser.add_argument("--corpus", default="v1", help="Corpus label (e.g. v1 or v2)")
    parser.add_argument("--cache-dir", default="bench_corpus_cache", help="Directory for cached source files")
    parser.add_argument("--baseline-takc", help="Path to baseline takc binary")
    parser.add_argument("--candidate-takc", help="Path to candidate takc binary")
    parser.add_argument("--baseline-label", default="v2.11.1", help="Display label for baseline binary")
    parser.add_argument("--baseline-archive-sha256", default="", help="Pinned SHA-256 of baseline archive")
    parser.add_argument("--candidate-commit", default="", help="Candidate commit SHA")
    parser.add_argument("--main-commit", default="", help="origin/main commit SHA")
    parser.add_argument("--presets", default=DEFAULT_PRESETS, help="Comma-separated TAK-X presets")
    parser.add_argument("--compat-presets", default=DEFAULT_COMPAT_PRESETS, help="Comma-separated TAK 2.3.3 compat presets")
    parser.add_argument("--json", help="Output JSON report path")
    parser.add_argument("--render-summary", help="Render Markdown summary from JSON report and exit")
    parser.add_argument("--smoke-wav", help="Optional single local WAV path for quick smoke testing")
    parser.add_argument("--self-test", action="store_true", help="Run self-tests and exit")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()

    if args.render_summary:
        doc = json.loads(Path(args.render_summary).read_text(encoding="utf-8"))
        print(render_summary_markdown(doc))
        return 0

    if not args.baseline_takc or not args.candidate_takc:
        parser.error("--baseline-takc and --candidate-takc are required")
    if not args.smoke_wav and not args.manifest:
        parser.error("--manifest is required unless --smoke-wav is set")

    presets = [p.strip() for p in args.presets.split(",") if p.strip()]
    compat_presets = [p.strip() for p in args.compat_presets.split(",") if p.strip()]
    if not presets:
        parser.error("--presets must be non-empty")

    base_takc = Path(args.baseline_takc).resolve()
    cand_takc = Path(args.candidate_takc).resolve()
    for bin_path in (base_takc, cand_takc):
        if not bin_path.is_file():
            raise FileNotFoundError(f"takc binary not found: {bin_path}")

    base_ver = get_takc_version(base_takc)
    cand_ver = get_takc_version(cand_takc)
    base_takc_sha = sha256_file(base_takc)
    cand_takc_sha = sha256_file(cand_takc)

    print(f"[byte-compare] corpus={args.corpus}", flush=True)
    print(f"[byte-compare] baseline={args.baseline_label} ({base_ver}) sha256={base_takc_sha[:12]}", flush=True)
    print(f"[byte-compare] candidate={args.candidate_commit or 'local'} ({cand_ver}) sha256={cand_takc_sha[:12]}", flush=True)

    pairs: list[dict] = []
    with tempfile.TemporaryDirectory(prefix="takx_byte_cmp_") as td_s:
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
                    "wav_path": wav_path,
                    "pcm": pcm,
                }
            ]
            manifest_rel = wav_path.name
            manifest_sha = sha256_file(wav_path)
        else:
            manifest_path = Path(args.manifest).resolve()
            manifest, manifest_sha = load_manifest(manifest_path)
            validate_manifest(manifest)
            tracks = prepare_excerpts(manifest, Path(args.cache_dir).resolve(), work_dir, flac_bin=None)
            try:
                manifest_rel = str(manifest_path.relative_to(ROOT)).replace("\\", "/")
            except ValueError:
                manifest_rel = str(manifest_path)

        scratch = work_dir / "scratch"
        scratch.mkdir(parents=True, exist_ok=True)
        for track in tracks:
            tid = track["id"]
            wav_path = track["wav_path"]
            is_pcm = track.get("sample_format", "pcm") == "pcm"

            for preset in presets:
                label = f"{tid} takx -{preset}"
                base_out = scratch / f"base_{tid}_{preset}.takx"
                cand_out = scratch / f"cand_{tid}_{preset}.takx"
                dec_wav = scratch / f"dec_{tid}_{preset}.wav"
                try:
                    _run_checked([str(base_takc), "-e", "-x", f"-{preset}", "-overwrite", "-q", str(wav_path), str(base_out)], f"baseline {label}")
                    _run_checked([str(cand_takc), "-e", "-x", f"-{preset}", "-overwrite", "-q", str(wav_path), str(cand_out)], f"candidate {label}")
                    _verify_decode_bit_exact(cand_takc, cand_out, dec_wav, track, label)
                    rec = _compare_file_pair(tid, "takx", preset, base_out, cand_out)
                    pairs.append(rec)
                    status = "EQUAL" if rec["equal"] else "DIFF"
                    print(
                        f"  [{status}] {label}: base={rec['baseline_bytes']:,} B ({rec['baseline_sha256'][:12]}) "
                        f"cand={rec['candidate_bytes']:,} B ({rec['candidate_sha256'][:12]})",
                        flush=True,
                    )
                finally:
                    base_out.unlink(missing_ok=True)
                    cand_out.unlink(missing_ok=True)
                    dec_wav.unlink(missing_ok=True)

            if is_pcm:
                for preset in compat_presets:
                    label = f"{tid} compat -{preset}"
                    base_out = scratch / f"base_{tid}_compat_{preset}.tak"
                    cand_out = scratch / f"cand_{tid}_compat_{preset}.tak"
                    dec_wav = scratch / f"dec_{tid}_compat_{preset}.wav"
                    try:
                        _run_checked(
                            [str(base_takc), "-e", "-tak", f"-{preset}", "-md5", "-overwrite", "-q", str(wav_path), str(base_out)],
                            f"baseline {label}",
                        )
                        _run_checked(
                            [str(cand_takc), "-e", "-tak", f"-{preset}", "-md5", "-overwrite", "-q", str(wav_path), str(cand_out)],
                            f"candidate {label}",
                        )
                        _verify_decode_bit_exact(cand_takc, cand_out, dec_wav, track, label)
                        rec = _compare_file_pair(tid, "compat", preset, base_out, cand_out)
                        pairs.append(rec)
                        status = "EQUAL" if rec["equal"] else "DIFF"
                        print(
                            f"  [{status}] {label}: base={rec['baseline_bytes']:,} B ({rec['baseline_sha256'][:12]}) "
                            f"cand={rec['candidate_bytes']:,} B ({rec['candidate_sha256'][:12]})",
                            flush=True,
                        )
                    finally:
                        base_out.unlink(missing_ok=True)
                        cand_out.unlink(missing_ok=True)
                        dec_wav.unlink(missing_ok=True)

    diffs = [p for p in pairs if not p["equal"]]
    equal_pairs = len(pairs) - len(diffs)
    doc = {
        "schema_version": 1,
        "corpus": args.corpus,
        "manifest": manifest_rel,
        "manifest_sha256": manifest_sha,
        "tracks_count": len(tracks),
        "presets": presets,
        "compat_presets": compat_presets,
        "baseline": {
            "label": args.baseline_label,
            "version": base_ver,
            "archive_sha256": args.baseline_archive_sha256,
            "takc_sha256": base_takc_sha,
        },
        "candidate": {
            "commit": args.candidate_commit,
            "main_commit": args.main_commit,
            "version": cand_ver,
            "takc_sha256": cand_takc_sha,
        },
        "total_pairs": len(pairs),
        "equal_pairs": equal_pairs,
        "diff_count": len(diffs),
        "all_equal": len(diffs) == 0,
        "verified_bit_exact": True,
        "diffs": diffs,
        "pairs": pairs,
    }

    if args.json:
        out_path = Path(args.json)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8", newline="\n")

    print(
        f"SUMMARY [compare_corpus_bytes]: corpus={args.corpus} equal={equal_pairs}/{len(pairs)} diffs={len(diffs)}",
        flush=True,
    )
    return 0 if not diffs else 1


if __name__ == "__main__":
    raise SystemExit(main())
