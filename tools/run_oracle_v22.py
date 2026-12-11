#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Run TAK-X Format 2.2 oracle probes (Item 9) on the pinned public corpus."""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(ROOT / "tools"))

import bench_public  # noqa: E402


def render_markdown_summary(doc: dict) -> str:
    lines = [
        "### Format 2.2 Oracle Probe Summary (Public Corpus)",
        "",
        "| Experiment | Preset | Measure | Result | Threshold | Decision Signal |",
        "| :--- | :--- | :--- | ---: | ---: | :--- |",
    ]
    presets = doc.get("presets", [])
    for pr in presets:
        pname = pr["preset"]
        e91 = pr["exp_9_1_bias_combiner"]
        best91 = max(
            e91["loco_bias_sslms_save_pct"],
            e91["ema_bias_sslms_save_pct"],
            e91["ema_bias_only_save_pct"],
            e91["sslms_only_save_pct"],
        )
        lines.append(
            f"| 9.1 Bias + SSLMS combiner | `{pname}` | loco=`{e91['loco_bias_sslms_save_pct']:.3f}%`, ema=`{e91['ema_bias_sslms_save_pct']:.3f}%`, best=`{e91['best_of_all_save_pct']:.3f}%` | `{best91:.3f}%` | `0.300%` | {'PASS' if best91 >= 0.3 else 'MISS'} |"
        )
        e92 = pr["exp_9_2_backward_rans"]
        best92 = max(e92["seq_competed_save_pct"], e92["lane4_competed_save_pct"])
        lines.append(
            f"| 9.2 Backward-adaptive rANS | `{pname}` | seq_comp=`{e92['seq_competed_save_pct']:.3f}%`, seq_stand=`{e92['seq_standalone_save_pct']:.3f}%`, lane4=`{e92['lane4_competed_save_pct']:.3f}%` | `{best92:.3f}%` | `0.300%` | {'PASS' if best92 >= 0.3 else 'MISS'} |"
        )
        e93 = pr["exp_9_3_nlms_carry_k8"]
        best93 = max(e93["carry_whole_save_pct"], e93["carry_matching_save_pct"], e93["carry_rescaled_save_pct"])
        lines.append(
            f"| 9.3 NLMS carry (K=8) | `{pname}` | whole=`{e93['carry_whole_save_pct']:.3f}%`, match=`{e93['carry_matching_save_pct']:.3f}%`, rescale=`{e93['carry_rescaled_save_pct']:.3f}%` | `{best93:.3f}%` | `0.200%` | {'PASS' if best93 >= 0.2 else 'MISS'} |"
        )
        if pname == "p4m":
            e94 = pr["exp_9_4_long_joint_lms"]
            best94 = max(
                e94["sign_lms_1024_save_pct"],
                e94["sign_lms_2048_save_pct"],
                e94["huber_nlms_1024_save_pct"],
                e94["huber_nlms_2048_save_pct"],
            )
            lines.append(
                f"| 9.4 Long joint LMS (1024..2048) | `p4m` | sign1024=`{e94['sign_lms_1024_save_pct']:.3f}%` (+`{e94['sign_lms_1024_added_macs_pct']:.1f}%` macs), huber2048=`{e94['huber_nlms_2048_save_pct']:.3f}%` (+`{e94['huber_nlms_2048_added_macs_pct']:.1f}%` macs) | `{best94:.3f}%` | `0.500%` | {'PASS' if best94 >= 0.5 else 'MISS'} |"
            )
        if pname in ("p2", "p4m"):
            tot_cf = sum(int(t["channel_frames"]) for t in pr["exp_9_5_sparse_scan"])
            tot_raw = sum(int(t["raw_lt_half_range"]) for t in pr["exp_9_5_sparse_scan"])
            tot_wb = sum(int(t["wb_lt_half_range"]) for t in pr["exp_9_5_sparse_scan"])
            tot_st = sum(int(t["strict_sparse"]) for t in pr["exp_9_5_sparse_scan"])
            lines.append(
                f"| 9.5 Sparse-histogram scan | `{pname}` | ch_frames=`{tot_cf}`, raw<R/2=`{tot_raw}`, wb<R/2=`{tot_wb}` | `strict={tot_st}/{tot_cf}` | corpus scan | info |"
            )
    return "\n".join(lines) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser(description="Run TAK-X Format 2.2 oracles on the public corpus.")
    ap.add_argument("--manifest", default=str(ROOT / "tools" / "public_corpus.json"))
    ap.add_argument("--cache-dir", default=str(ROOT / "build" / "public_corpus_cache"))
    ap.add_argument("--oracle", required=True, help="Path to takx_oracle_v22 executable")
    ap.add_argument("--presets", default="p2,p3,p4m")
    ap.add_argument("--threads", type=int, default=4)
    ap.add_argument("--json", required=True, help="Output JSON report path")
    ap.add_argument("--render-markdown", action="store_true", help="Render Markdown summary from existing --json file")
    args = ap.parse_args()

    if args.render_markdown:
        doc = json.loads(Path(args.json).read_text(encoding="utf-8"))
        sys.stdout.write(render_markdown_summary(doc))
        return 0

    manifest, _ = bench_public.load_manifest(Path(args.manifest))
    bench_public.validate_manifest(manifest)

    with tempfile.TemporaryDirectory(prefix="takx_oracle_v22_") as td_s:
        tracks = bench_public.prepare_excerpts(manifest, Path(args.cache_dir).resolve(), Path(td_s), None)
        wavs = [str(t["wav_path"]) for t in tracks]
        cmd = [
            str(Path(args.oracle).resolve()),
            "--presets",
            args.presets,
            "--threads",
            str(args.threads),
            "--json",
            args.json,
        ] + wavs
        subprocess.run(cmd, check=True)

    doc = json.loads(Path(args.json).read_text(encoding="utf-8"))
    sys.stdout.write("\n" + render_markdown_summary(doc))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
