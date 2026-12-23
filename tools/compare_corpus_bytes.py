#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Byte-exact encoded output comparison across public corpora between two takc binaries.

Encodes every track of a pinned public corpus manifest at every requested preset
with both the previous release `takc` and the candidate `takc`, prints the full
64-hex SHA-256 of both outputs for every encoded file, verifies the candidate
decodes bit-exact PCM, checks any byte difference against explicit structured
declarations under the current version in `CHANGELOG.md`, writes a JSON report,
and exits non-zero on any unlisted byte difference.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from bench_public import extract_wav_pcm, load_manifest, prepare_excerpts, sha256_file, validate_manifest

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_PRESETS = "p0,p1,p2,p2e,p3,p4,p4m"
DEFAULT_COMPAT_PRESETS = "p2,p4m"
SEMVER_TAG_RE = re.compile(r"^v(\d+)\.(\d+)\.(\d+)$")
VERSION_STR_RE = re.compile(r'#define\s+TAKX_VERSION_STRING\s+"(\d+\.\d+\.\d+)"')
HEADING_VER_RE = re.compile(r"^## \[([^\]]+)\]")
BYTE_CHANGE_DECL_RE = re.compile(
    r"^\s*-\s*Byte\s+change:\s*`(takx|compat)/-(p[0-9]+[a-z]*)`\s*\(([^)]+)\)\s*$"
)
BACKTICK_ITEM_RE = re.compile(r"`([^`]+)`")


def read_version_string(root: Path = ROOT) -> str:
    vh = root / "include" / "takx" / "version.hpp"
    txt = vh.read_text(encoding="utf-8")
    m = VERSION_STR_RE.search(txt)
    if not m:
        raise ValueError(f"Could not find TAKX_VERSION_STRING in {vh}")
    return m.group(1)


def resolve_prev_tag(root: Path = ROOT, current_version: str | None = None) -> str:
    ver_str = current_version or read_version_string(root)
    vm = re.fullmatch(r"(\d+)\.(\d+)\.(\d+)", ver_str)
    if not vm:
        raise ValueError(f"Invalid current version string: {ver_str!r}")
    cur_tuple = tuple(int(g) for g in vm.groups())

    out = subprocess.check_output(
        ["git", "tag", "--list", "v*.*.*"],
        cwd=str(root),
        text=True,
        encoding="utf-8",
    )
    candidates: list[tuple[tuple[int, int, int], str]] = []
    for raw in out.splitlines():
        tag = raw.strip()
        m = SEMVER_TAG_RE.match(tag)
        if not m:
            continue
        t = tuple(int(g) for g in m.groups())
        if t < cur_tuple:
            candidates.append((t, tag))
    if not candidates:
        raise RuntimeError(f"No previous release tag strictly less than v{ver_str} found in git tags")
    candidates.sort()
    return candidates[-1][1]


def extract_current_changelog_sections(changelog_text: str, current_version: str) -> str:
    """Return ONLY lines inside `## [Unreleased]` and `## [<current_version>]`."""
    out: list[str] = []
    in_allowed = False
    targets = {"Unreleased", current_version}
    for line in changelog_text.splitlines():
        m = HEADING_VER_RE.match(line.strip())
        if m:
            in_allowed = m.group(1).strip() in targets
            continue
        if in_allowed:
            out.append(line)
    return "\n".join(out)


def parse_changelog_byte_changes(
    changelog_text: str,
    current_version: str,
) -> dict[tuple[str, str], set[str]]:
    """Parse explicit structured byte-change declarations from the current version section only.

    Accepted syntax (one per line, inside `## [Unreleased]` or `## [<current_version>]`):
      - Byte change: `takx/-p2` (`track_a`, `track_b`)
      - Byte change: `takx/-p4m` (`all`)
      - Byte change: `compat/-p2` (`*`)
    """
    scoped = extract_current_changelog_sections(changelog_text, current_version)
    allowed: dict[tuple[str, str], set[str]] = {}
    for line in scoped.splitlines():
        m = BYTE_CHANGE_DECL_RE.match(line)
        if not m:
            continue
        mode, preset, raw_targets = m.group(1), m.group(2), m.group(3)
        items = [x.strip() for x in BACKTICK_ITEM_RE.findall(raw_targets) if x.strip()]
        if not items:
            continue
        key = (mode, preset)
        bucket = allowed.setdefault(key, set())
        for item in items:
            if item in ("all", "*"):
                bucket.add("*")
            else:
                bucket.add(item)
    return allowed


def is_diff_listed(diff: dict, allowed: dict[tuple[str, str], set[str]]) -> bool:
    key = (str(diff["mode"]), str(diff["preset"]))
    tracks = allowed.get(key)
    if not tracks:
        return False
    return ("*" in tracks) or (str(diff["track_id"]) in tracks)


def evaluate_pairs(
    pairs: list[dict],
    allowed: dict[tuple[str, str], set[str]],
) -> tuple[list[dict], list[dict], list[dict]]:
    diffs: list[dict] = []
    listed_diffs: list[dict] = []
    unlisted_diffs: list[dict] = []
    for p in pairs:
        if p["equal"]:
            p["listed_in_changelog"] = False
            continue
        listed = is_diff_listed(p, allowed)
        p["listed_in_changelog"] = listed
        diffs.append(p)
        if listed:
            listed_diffs.append(p)
        else:
            unlisted_diffs.append(p)
    return diffs, listed_diffs, unlisted_diffs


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
        f"- **Result:** `{doc['equal_pairs']}/{doc['total_pairs']}` equal (`diffs={doc['diff_count']}`, `listed={len(doc.get('listed_diffs', []))}`, `unlisted={len(doc.get('unlisted_diffs', []))}`, `passed={doc.get('passed', doc.get('all_equal'))}`)",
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
            "| Track | Mode | Preset | Status | Baseline (B) | Candidate (B) | Baseline SHA-256 | Candidate SHA-256 |",
            "| :--- | :--- | :--- | :--- | ---: | ---: | :--- | :--- |",
        ])
        for d in diffs:
            st = "LISTED" if d.get("listed_in_changelog") else "UNLISTED"
            lines.append(
                f"| `{d['track_id']}` | `{d['mode']}` | `-{d['preset']}` | `{st}` | "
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

    a = b"TAKX_FRAME_PAYLOAD_0123456789ABCDEF"
    flipped = a[:-1] + bytes([a[-1] ^ 0x01])
    t1 = "01_bach_wtc_c_major_16b_44k"
    t2 = "02_other_track"

    # 1. Equal bytes -> PASS
    same = compare_bytes_pair(t1, "takx", "p2", a, a)
    d, lst, unl = evaluate_pairs([same], parse_changelog_byte_changes("## [2.13.0]\n", "2.13.0"))
    check("equal_bytes_pass", same["equal"] and not d and not unl, f"sha={same['baseline_sha256'][:12]}")

    # 2. 1-byte equal-length diff with empty changelog -> FAIL (unlisted)
    diff1 = compare_bytes_pair(t1, "takx", "p2", a, flipped)
    d, lst, unl = evaluate_pairs([diff1], parse_changelog_byte_changes("## [2.13.0]\n", "2.13.0"))
    check(
        "equal_len_1byte_unlisted_fail",
        (not diff1["equal"])
        and diff1["baseline_bytes"] == diff1["candidate_bytes"]
        and diff1["baseline_sha256"] != diff1["candidate_sha256"]
        and len(unl) == 1
        and len(lst) == 0,
        f"bytes={diff1['baseline_bytes']}=={diff1['candidate_bytes']} unlisted={len(unl)}",
    )

    # 3. Unrelated prose mentioning -p2 and track_id must NOT allow diff
    prose_cl = (
        "## [2.13.0]\n"
        f"- Optimized takx `-p2` encoder loop; tested on {t1} with no planned changes.\n"
    )
    diff_prose = compare_bytes_pair(t1, "takx", "p2", a, flipped)
    d, lst, unl = evaluate_pairs([diff_prose], parse_changelog_byte_changes(prose_cl, "2.13.0"))
    check("prose_mention_not_allowlisted", len(unl) == 1 and len(lst) == 0, f"unlisted={len(unl)}")

    # 4. Explicit structured declaration allows matching diff
    decl_cl = f"## [2.13.0]\n- Byte change: `takx/-p2` (`{t1}`)\n"
    allowed4 = parse_changelog_byte_changes(decl_cl, "2.13.0")
    diff_ok = compare_bytes_pair(t1, "takx", "p2", a, flipped)
    d, lst, unl = evaluate_pairs([diff_ok], allowed4)
    check("explicit_decl_allows_track", len(lst) == 1 and len(unl) == 0, f"listed={len(lst)}")

    # 5. Another unlisted track at the same preset -p2 still fails
    diff_other = compare_bytes_pair(t2, "takx", "p2", a, flipped)
    d, lst, unl = evaluate_pairs([diff_other], allowed4)
    check("unlisted_track_same_preset_fail", len(unl) == 1 and len(lst) == 0, f"unlisted={len(unl)}")

    # 6. Explicit `all` for takx/-p4m passes -p4m while unlisted -p2 fails
    all_cl = "## [2.13.0]\n- Byte change: `takx/-p4m` (`all`)\n"
    allowed6 = parse_changelog_byte_changes(all_cl, "2.13.0")
    d6, lst6, unl6 = evaluate_pairs(
        [compare_bytes_pair(t1, "takx", "p4m", a, flipped), compare_bytes_pair(t1, "takx", "p2", a, flipped)],
        allowed6,
    )
    check(
        "all_decl_scoped_to_preset",
        len(lst6) == 1 and lst6[0]["preset"] == "p4m" and len(unl6) == 1 and unl6[0]["preset"] == "p2",
        f"listed={len(lst6)} unlisted={len(unl6)}",
    )

    # 7. Declaration under older version does NOT allow diff in current version
    old_cl = f"## [2.13.0]\n- Minor doc edit.\n\n## [2.11.0] - 2026-12-20\n- Byte change: `takx/-p2` (`{t1}`)\n"
    d7, lst7, unl7 = evaluate_pairs(
        [compare_bytes_pair(t1, "takx", "p2", a, flipped)],
        parse_changelog_byte_changes(old_cl, "2.13.0"),
    )
    check("older_version_decl_ignored", len(unl7) == 1 and len(lst7) == 0, f"unlisted={len(unl7)}")

    # 8. Different length also detected
    diff_len = compare_bytes_pair(t1, "takx", "p2", a, a + b"\x00")
    check(
        "different_length_detected",
        (not diff_len["equal"]) and diff_len["baseline_bytes"] != diff_len["candidate_bytes"],
        f"bytes={diff_len['baseline_bytes']}!={diff_len['candidate_bytes']}",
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
    parser.add_argument("--baseline-label", default="prev-release", help="Display label for baseline binary")
    parser.add_argument("--baseline-archive-sha256", default="", help="Pinned SHA-256 of baseline archive")
    parser.add_argument("--candidate-commit", default="", help="Candidate commit SHA")
    parser.add_argument("--main-commit", default="", help="origin/main commit SHA")
    parser.add_argument("--presets", default=DEFAULT_PRESETS, help="Comma-separated TAK-X presets")
    parser.add_argument("--compat-presets", default=DEFAULT_COMPAT_PRESETS, help="Comma-separated TAK 2.3.3 compat presets")
    parser.add_argument("--changelog", default="", help="Path to CHANGELOG.md for structured byte-change declarations")
    parser.add_argument("--current-version", default="", help="Override current version for CHANGELOG lookup")
    parser.add_argument("--json", help="Output JSON report path")
    parser.add_argument("--render-summary", help="Render Markdown summary from JSON report and exit")
    parser.add_argument("--smoke-wav", help="Optional single local WAV path for quick smoke testing")
    parser.add_argument("--resolve-prev-tag", action="store_true", help="Print highest semver git tag < current version and exit")
    parser.add_argument("--self-test", action="store_true", help="Run self-tests and exit")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()

    if args.resolve_prev_tag:
        print(resolve_prev_tag(ROOT, current_version=args.current_version or None))
        return 0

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

    current_version = args.current_version or read_version_string(ROOT)
    allowed: dict[tuple[str, str], set[str]] = {}
    if args.changelog:
        cl_path = Path(args.changelog)
        if not cl_path.is_file():
            raise FileNotFoundError(f"Changelog file not found: {cl_path}")
        allowed = parse_changelog_byte_changes(cl_path.read_text(encoding="utf-8"), current_version)

    base_takc = Path(args.baseline_takc).resolve()
    cand_takc = Path(args.candidate_takc).resolve()
    for bin_path in (base_takc, cand_takc):
        if not bin_path.is_file():
            raise FileNotFoundError(f"takc binary not found: {bin_path}")

    base_ver = get_takc_version(base_takc)
    cand_ver = get_takc_version(cand_takc)
    base_takc_sha = sha256_file(base_takc)
    cand_takc_sha = sha256_file(cand_takc)

    print(
        f"[compare] corpus={args.corpus} base={args.baseline_label} ({base_takc_sha[:12]}) "
        f"cand={args.candidate_commit[:7] or 'local'} ({cand_takc_sha[:12]}) "
        f"version={current_version} declared_changes={len(allowed)}",
        flush=True,
    )

    pairs: list[dict] = []
    manifest_sha = ""
    manifest_rel = ""

    with tempfile.TemporaryDirectory(prefix="takx_byte_cmp_") as td_s:
        work_dir = Path(td_s)
        if args.smoke_wav:
            wav_p = Path(args.smoke_wav).resolve()
            sr, ch, bps, sfmt, pcm = extract_wav_pcm(wav_p)
            tracks = [{
                "id": wav_p.stem,
                "wav_path": wav_p,
                "sample_rate": sr,
                "channels": ch,
                "bits_per_sample": bps,
                "sample_format": sfmt,
                "pcm": pcm,
            }]
            manifest_rel = wav_p.name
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
                    _run_checked(
                        [str(base_takc), "-e", "-x", f"-{preset}", "-overwrite", "-q", str(wav_path), str(base_out)],
                        f"baseline {label}",
                    )
                    _run_checked(
                        [str(cand_takc), "-e", "-x", f"-{preset}", "-overwrite", "-q", str(wav_path), str(cand_out)],
                        f"candidate {label}",
                    )
                    _verify_decode_bit_exact(cand_takc, cand_out, dec_wav, track, label)
                    rec = _compare_file_pair(tid, "takx", preset, base_out, cand_out)
                    pairs.append(rec)
                    if rec["equal"]:
                        status = "EQUAL"
                    elif is_diff_listed(rec, allowed):
                        status = "LISTED_DIFF"
                    else:
                        status = "DIFF"
                    print(
                        f"  [{status}] {label}: "
                        f"last={rec['baseline_sha256']} ({rec['baseline_bytes']:,} B) "
                        f"cand={rec['candidate_sha256']} ({rec['candidate_bytes']:,} B)",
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
                        if rec["equal"]:
                            status = "EQUAL"
                        elif is_diff_listed(rec, allowed):
                            status = "LISTED_DIFF"
                        else:
                            status = "DIFF"
                        print(
                            f"  [{status}] {label}: "
                            f"last={rec['baseline_sha256']} ({rec['baseline_bytes']:,} B) "
                            f"cand={rec['candidate_sha256']} ({rec['candidate_bytes']:,} B)",
                            flush=True,
                        )
                    finally:
                        base_out.unlink(missing_ok=True)
                        cand_out.unlink(missing_ok=True)
                        dec_wav.unlink(missing_ok=True)

    diffs, listed_diffs, unlisted_diffs = evaluate_pairs(pairs, allowed)
    equal_pairs = len(pairs) - len(diffs)
    passed = len(unlisted_diffs) == 0
    doc = {
        "schema_version": 2,
        "corpus": args.corpus,
        "manifest": manifest_rel,
        "manifest_sha256": manifest_sha,
        "tracks_count": len(tracks),
        "presets": presets,
        "compat_presets": compat_presets,
        "current_version": current_version,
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
        "listed_diff_count": len(listed_diffs),
        "unlisted_diff_count": len(unlisted_diffs),
        "all_equal": len(diffs) == 0,
        "passed": passed,
        "verified_bit_exact": True,
        "diffs": diffs,
        "listed_diffs": listed_diffs,
        "unlisted_diffs": unlisted_diffs,
        "pairs": pairs,
    }

    if args.json:
        out_path = Path(args.json)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8", newline="\n")

    print(
        f"SUMMARY [compare_corpus_bytes]: corpus={args.corpus} equal={equal_pairs}/{len(pairs)} "
        f"diffs={len(diffs)} listed={len(listed_diffs)} unlisted={len(unlisted_diffs)} passed={passed}",
        flush=True,
    )
    if unlisted_diffs:
        print(
            f"FAIL [compare_corpus_bytes]: {len(unlisted_diffs)} encoded output(s) differ from "
            f"{args.baseline_label} without a matching `- Byte change: `<mode>/-<preset>` (`<track_id>` | `all`)` "
            f"declaration under `## [{current_version}]` in CHANGELOG.md",
            file=sys.stderr,
        )
        for d in unlisted_diffs[:20]:
            print(
                f"  - {d['track_id']} {d['mode']} -{d['preset']}: "
                f"last={d['baseline_sha256']} ({d['baseline_bytes']:,} B) != "
                f"cand={d['candidate_sha256']} ({d['candidate_bytes']:,} B)",
                file=sys.stderr,
            )
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
