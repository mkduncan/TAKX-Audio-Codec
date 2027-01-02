#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Size and speed of the TAK-X presets against FLAC -8, for the preset guide of the README.

The integer tracks of Public Corpus v2, one thread, every codec in turns, median of the runs. Each decoded file is
compared with its source. `--update-guide` writes the table of the README and the one of `takc --help` from one result
for Windows and one for Linux.
"""

from __future__ import annotations

import argparse
import json
import platform
import statistics
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from bench_competitor_timing import _get_cpu_model, _get_version_line, _run_decode_pass, _run_encode_pass
from bench_public import load_manifest, prepare_excerpts, validate_manifest

ROOT = Path(__file__).resolve().parent.parent
MANIFEST = ROOT / "tools" / "public_corpus_v2.json"
PURPOSE = {
    "p0": "Recording, drafts, and slow machines: the fastest to write and to read",
    "p1": "Large libraries in little time",
    "p2": "The default, for everyday use",
    "p3": "Smaller than the default, and still quick to read",
    "p4": "Archives; `-p4m` saves a little more",
    "p4m": "Archives, where each byte counts and time does not",
}
HELP = {
    "p0": "fastest",
    "p1": "large libraries",
    "p2": "everyday use",
    "p3": "smaller files",
    "p4": "archives",
    "p4m": "smallest files",
}


def _codec_defs(takc: str, flac: str) -> dict[str, dict]:
    defs = {
        "flac_8": {
            "ext": ".flac",
            "enc_cmd": lambda i, o: [flac, "-f", "-s", "-8", "--no-padding", "-o", str(o), str(i)],
            "dec_cmd": lambda i, o: [flac, "-d", "-f", "-s", "-o", str(o), str(i)],
        }
    }
    for p in PURPOSE:
        defs[p] = {
            "ext": ".takx",
            "enc_cmd": lambda i, o, p=p: [takc, "-e", "-x", f"-{p}", "-tn1", "-overwrite", "-q", str(i), str(o)],
            "dec_cmd": lambda i, o: [takc, "-d", "-tn1", "-overwrite", "-q", str(i), str(o)],
        }
    return defs


def measure(args: argparse.Namespace) -> None:
    takc, flac = str(Path(args.takc).resolve()), str(Path(args.flac).resolve())
    defs = _codec_defs(takc, flac)
    manifest, _ = load_manifest(MANIFEST)
    validate_manifest(manifest)
    with tempfile.TemporaryDirectory(prefix="takx_presets_") as td:
        work = Path(td)
        tracks = prepare_excerpts(manifest, Path(args.cache_dir).resolve(), work, flac_bin=flac)
        tracks = [t for t in tracks if t.get("sample_format", "pcm") == "pcm"]
        encode: dict[str, list[float]] = {c: [] for c in defs}
        decode: dict[str, list[float]] = {c: [] for c in defs}
        sizes: dict[str, dict[str, int]] = {}
        for r in range(args.runs):
            for c, d in defs.items():
                seconds, got = _run_encode_pass(c, d, tracks, work / c)
                encode[c].append(seconds)
                if sizes.setdefault(c, got) != got:
                    raise RuntimeError(f"{c} wrote other sizes in run {r + 1}")
                passes = [_run_decode_pass(c, d, tracks, work / c, work / "dec", k == 0) for k in range(4)]
                decode[c].append(statistics.median(passes[1:]))
            print(f"[presets] run {r + 1} of {args.runs}", flush=True)
    enc = {c: statistics.median(v) for c, v in encode.items()}
    dec = {c: statistics.median(v) for c, v in decode.items()}
    total = {c: sum(v.values()) for c, v in sizes.items()}
    result = {
        "corpus": "public_corpus_v2, integer tracks",
        "tracks": len(tracks),
        "pcm_bytes": sum(int(t["pcm_bytes"]) for t in tracks),
        "commit": args.commit,
        "run_id": args.run_id,
        "platform": platform.system(),
        "cpu_model": args.cpu_model or _get_cpu_model(),
        "takc": _get_version_line([takc, "--version"]),
        "flac": _get_version_line([flac, "--version"]),
        "runs": args.runs,
        "presets": {
            c: {
                "bytes": total[c],
                "size_vs_flac_8": round(total[c] / total["flac_8"], 5),
                "encode_speed_vs_flac_8": round(enc["flac_8"] / enc[c], 4),
                "decode_speed_vs_flac_8": round(dec["flac_8"] / dec[c], 4),
            }
            for c in defs
        },
    }
    Path(args.json).write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(json.dumps(result, indent=2))


def _times(v: float) -> str:
    return f"`{v:.2f}x`" if v < 9.95 else f"`{v:.1f}x`"


def table(windows: dict, linux: dict) -> str:
    """Speeds above 1x are faster than FLAC -8."""
    for key in ("tracks", "pcm_bytes", "commit"):
        if windows[key] != linux[key]:
            raise ValueError(f"the two results differ in {key}")
    rows = [
        "| Preset | For | Size against FLAC `-8` | Encodes, Windows / Linux | Decodes, Windows / Linux |",
        "| :--- | :--- | ---: | ---: | ---: |",
    ]
    for p, purpose in PURPOSE.items():
        w, x = windows["presets"][p], linux["presets"][p]
        if w["bytes"] != x["bytes"]:
            raise ValueError(f"-{p} wrote other sizes on the two systems")
        speeds = [
            f"{_times(w[k])} / {_times(x[k])}" for k in ("encode_speed_vs_flac_8", "decode_speed_vs_flac_8")
        ]
        rows.append(f"| `-{p}` | {purpose} | `{100 * (w['size_vs_flac_8'] - 1):+.1f}%` | {speeds[0]} | {speeds[1]} |")
    runs = " and ".join(
        f"[`{i}`](https://github.com/mkduncan/TAKX-Audio-Codec/actions/runs/{i})"
        for i in dict.fromkeys(str(r["run_id"]) for r in (windows, linux))
    )
    rows += [
        "",
        "Speeds are for one thread, as a multiple of that of FLAC `-8`: `2.00x` needs half its time. Size and speed are "
        f"from run {runs} on `{windows['commit'][:7]}`, with the {windows['tracks']} integer tracks of Public Corpus v2, `{windows['flac']}`, Windows "
        f"on {windows['cpu_model']}, and Linux on {linux['cpu_model']}. Both programs were built from their sources, with "
        "MSVC on Windows and with GCC on Linux. Other processors and compilers give other ratios.",
    ]
    return "\n".join(rows)


def help_text(windows: dict, linux: dict) -> str:
    runs = " and ".join(dict.fromkeys(str(r["run_id"]) for r in (windows, linux)))
    lines = [
        "As .takx, against FLAC -8, one thread, on Windows / Linux:",
        "       for              size    encodes        decodes",
    ]
    for p, purpose in HELP.items():
        w, x = windows["presets"][p], linux["presets"][p]
        speeds = [f"{w[k]:.2f}x / {x[k]:.2f}x" for k in ("encode_speed_vs_flac_8", "decode_speed_vs_flac_8")]
        size = f"{100 * (w['size_vs_flac_8'] - 1):+.1f}%"
        lines.append(f"-{p:<5s} {purpose:<16s} {size:<7s} {speeds[0]:<14s} {speeds[1]}")
    lines.append(f"(measured in run {runs} of GitHub Actions; see \"Choosing a Preset\" in README.md)")
    return "\n".join(f'        << "{" " * 20}{line.replace(chr(34), chr(92) + chr(34))}\\n"' for line in lines)


def _replace(path: Path, start: str, end: str, new: str) -> None:
    head, rest = path.read_text(encoding="utf-8").split(start)
    _, tail = rest.split(end)
    path.write_text(f"{head}{start}\n{new}\n{end}{tail}", encoding="utf-8", newline="\n")


def update_guide(windows_json: Path, linux_json: Path) -> None:
    windows, linux = (json.loads(p.read_text(encoding="utf-8")) for p in (windows_json, linux_json))
    _replace(
        ROOT / "README.md",
        "<!-- PRESET_GUIDE_TABLE_START -->",
        "<!-- PRESET_GUIDE_TABLE_END -->",
        table(windows, linux),
    )
    _replace(
        ROOT / "src" / "cli" / "takc.cpp",
        "        // PRESET_GUIDE_START: written by tools/bench_presets.py",
        "        // PRESET_GUIDE_END",
        help_text(windows, linux),
    )


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--takc")
    ap.add_argument("--flac")
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--cache-dir", default="bench_corpus_cache")
    ap.add_argument("--json", default="presets.json")
    ap.add_argument("--commit", default="")
    ap.add_argument("--run-id", default="")
    ap.add_argument("--cpu-model", default="")
    ap.add_argument("--update-guide", nargs=2, metavar=("WINDOWS.json", "LINUX.json"), type=Path)
    args = ap.parse_args()
    if args.update_guide:
        update_guide(*args.update_guide)
    else:
        measure(args)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
