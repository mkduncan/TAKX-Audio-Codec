#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Automated documentation, benchmark arithmetic, version, and fixture drift checker.

Run locally or in CI to ensure README tables, docs/EXPERIMENTS.md E010 arithmetic,
generated SVG charts, version numbers, SPDX headers, and synthetic WAV fixtures
never drift from the codebase.

Usage:
    python tools/check_docs.py
    python tools/check_docs.py --tag v2.1.1
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import subprocess
import sys
import tempfile
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def strip_md(cell: str) -> str:
    s = cell.strip()
    s = s.replace("**", "").replace("`", "")
    return s.strip()


def parse_int_cell(cell: str) -> int:
    return int(strip_md(cell).replace(",", ""))


def parse_table_after(text: str, heading_substr: str) -> list[list[str]]:
    idx = text.find(heading_substr)
    if idx < 0:
        raise ValueError(f"Heading not found: {heading_substr}")
    lines = text[idx:].splitlines()
    rows: list[list[str]] = []
    in_table = False
    for line in lines:
        s = line.strip()
        if s.startswith("|") and s.endswith("|"):
            cells = [c.strip() for c in s.strip("|").split("|")]
            if not in_table:
                in_table = True
                continue  # header row
            if all(set(c) <= set("-: ") for c in cells):
                continue  # separator row
            rows.append(cells)
        elif in_table:
            break
    return rows


def check_stream_hashes_metadata(ver: str, path: Path, errors: list[str]) -> None:
    if not path.is_file():
        errors.append(f"Missing {path}")
        return
    try:
        doc = json.loads(path.read_text(encoding="utf-8"))
    except Exception as exc:
        errors.append(f"Invalid JSON in {path}: {exc}")
        return

    gen_on = str(doc.get("generated_on", ""))
    expected_tok = f"TAKX Audio Codec {ver}"
    if expected_tok not in gen_on:
        errors.append(f"{path.name} generated_on ({gen_on!r}) does not contain '{expected_tok}'")
    for m in re.finditer(r"TAKX Audio Codec\s+([0-9]+\.[0-9]+\.[0-9]+)", gen_on):
        found_ver = m.group(1)
        if found_ver != ver:
            errors.append(f"{path.name} generated_on contains stale version '{found_ver}' (expected '{ver}')")

    entries = doc.get("entries", {})
    n_tak233 = sum(1 for k in entries if k.startswith("tak233/"))
    if n_tak233 <= 0:
        errors.append(f"{path.name} has zero tak233/ entries")
    else:
        bva = str(doc.get("baseline_verified_against", ""))
        cm = re.search(r"\b(\d+)/(\d+)\s+TAK 2\.3\.3 streams\b", bva)
        if cm and (int(cm.group(1)) != n_tak233 or int(cm.group(2)) != n_tak233):
            errors.append(
                f"{path.name} baseline_verified_against claims {cm.group(1)}/{cm.group(2)} "
                f"TAK 2.3.3 streams, but entries contain {n_tak233}"
            )


def check_hosted_runner_times_text(label: str, text: str, errors: list[str]) -> None:
    """Reject absolute hosted-runner wall-clock timings while allowing clip lengths and fuzz budgets."""
    # Compound durations such as 1h50m, 1h50m44s, 2h12m25s, 44m47s, 11m4s, 5m10s
    compound_re = re.compile(r"\b\d+h(?:\d+m)?(?:\d+s)?\b|\b\d+m\d+s\b", re.IGNORECASE)
    # Millisecond tokens (never used for corpus clip lengths or fuzz campaign budgets)
    ms_re = re.compile(r"(?<![A-Za-z0-9_])\d+(?:\.\d+)?\s*ms\b", re.IGNORECASE)
    # Before/after or comparison seconds (e.g. "118.80 s -> 126.09 s", "1.76 s vs 85.22 s")
    cmp_re = re.compile(
        r"\d+(?:\.\d+)?\s*(?:s|sec|secs|seconds|min|mins|minute|minutes)\s*(?:->|→|vs\.?)\s*\d+(?:\.\d+)?",
        re.IGNORECASE,
    )
    # Hosted-runner per-input elapsed seconds (e.g. "max_slowest_s=131", "slowest=30")
    slowest_re = re.compile(r"\b(?:max_)?slowest(?:_s)?\s*[:=]\s*\d+", re.IGNORECASE)
    # Individual time tokens; ignore plural CRC-24s / SHA-256s
    tok_re = re.compile(
        r"(?<![A-Za-z0-9_-])(\d+(?:\.\d+)?)(?:\s*[–-]\s*(\d+(?:\.\d+)?))?\s*"
        r"(s|sec|secs|seconds|min|mins|minute|minutes)\b",
        re.IGNORECASE,
    )
    fuzz_ctx_re = re.compile(r"(?:fuzz|libfuzzer|shard|worker|timeout|cron|schedule|campaign|target)", re.IGNORECASE)
    allowed_fuzz_secs = {30.0, 60.0, 61.0, 120.0, 121.0, 600.0, 601.0, 1800.0}
    allowed_fuzz_mins = {10.0, 30.0}
    allowed_clip_secs = {1.5, 5.0, 10.0, 12.0, 15.0, 21.0, 25.0, 30.0, 35.0, 45.0, 60.0, 90.0, 180.0, 380.0}
    clip_ctx_re = re.compile(
        r"(?:excerpt|corpus|track|manifest|seek|wav|flac|decode\s+track|sine|synthetic|audio|length|duration|\u00d7|×|:\d|s`?\s+16-bit|s`?\s+24-bit|s`?\s+CC0)",
        re.IGNORECASE,
    )
    manifest_range_re = re.compile(
        r"(?:Archive\.org|Wikimedia|Musopen|Open Goldberg|generate_test_wavs)",
        re.IGNORECASE,
    )

    for lineno, line in enumerate(text.splitlines(), start=1):
        # Strip URLs so paths don't confuse the matcher
        scrub = re.sub(r"https?://\S+", "", line)
        # Skip plural CRC-24s / SHA-256s
        scrub = re.sub(r"\b(?:CRC-24|SHA-256)s\b", "", scrub, flags=re.IGNORECASE)
        if compound_re.search(scrub):
            m = compound_re.search(scrub)
            errors.append(f"{label}:{lineno}: forbidden hosted-runner absolute duration '{m.group(0)}'")
            continue
        if ms_re.search(scrub):
            m = ms_re.search(scrub)
            errors.append(f"{label}:{lineno}: forbidden hosted-runner absolute time '{m.group(0)}'")
            continue
        if cmp_re.search(scrub):
            m = cmp_re.search(scrub)
            errors.append(f"{label}:{lineno}: forbidden hosted-runner timing comparison '{m.group(0)}'")
            continue
        if slowest_re.search(scrub):
            m = slowest_re.search(scrub)
            errors.append(f"{label}:{lineno}: forbidden hosted-runner elapsed time '{m.group(0)}'")
            continue
        in_fuzz = bool(fuzz_ctx_re.search(scrub))
        in_clip = bool(clip_ctx_re.search(scrub))
        in_manifest_range = bool(manifest_range_re.search(scrub))
        for m in tok_re.finditer(scrub):
            lo_s, hi_s, unit = m.group(1), m.group(2), m.group(3).lower()
            nums = [float(lo_s)] + ([float(hi_s)] if hi_s is not None else [])
            raw_tok = m.group(0)
            is_min = unit.startswith("min")
            # Fuzz campaign budget allowlist (require "/target" for 30 s budget)
            if in_fuzz:
                if is_min and all(v in allowed_fuzz_mins for v in nums):
                    continue
                if not is_min and all(v in allowed_fuzz_secs for v in nums):
                    if nums != [30.0] or "/target" in scrub:
                        continue
            # Audio clip / manifest / seek duration allowlist
            if not is_min and hi_s is None and all(v in allowed_clip_secs for v in nums):
                if in_clip or "--seek=" in scrub or ("s:" in scrub and raw_tok in scrub):
                    continue
            if not is_min and hi_s is not None and in_manifest_range:
                continue
            # Check explicit "180.00 s" / "30.00 s" / "380.0 s" corpus lengths
            if not is_min and lo_s in ("30.0", "30.00", "180.0", "180.00", "380.0", "380.00") and hi_s is None:
                continue
            # Check explicit "in N s" or range timings
            if not is_min and nums == [10.0] and "excerpt" in scrub.lower():
                continue
            errors.append(f"{label}:{lineno}: forbidden hosted-runner absolute time '{raw_tok}'")


def _extract_verification_ci_sections(text: str) -> str:
    """Keep CI ledger / branch disposition (before Run 1) and CI Resumed onward, blanking local laptop Runs 1–12."""
    lines = text.splitlines()
    out: list[str] = []
    skipping = False
    for line in lines:
        if line.startswith("### Run 1 —"):
            skipping = True
        elif line.startswith("## CI Resumed"):
            skipping = False
        out.append("" if skipping else line)
    return "\n".join(out)


def _extract_experiments_ci_sections(text: str) -> str:
    """Keep CI experiment sections (from the public-corpus marker onward), blanking local laptop experiments."""
    marker = "Every experiment below was measured on the pinned CI public corpus"
    lines = text.splitlines()
    out: list[str] = []
    in_ci = False
    for line in lines:
        if marker in line:
            in_ci = True
        out.append(line if in_ci else "")
    return "\n".join(out)


def check_no_hosted_runner_times(errors: list[str]) -> None:
    targets: list[tuple[str, str]] = []
    cl = ROOT / "CHANGELOG.md"
    if cl.is_file():
        targets.append(("CHANGELOG.md", cl.read_text(encoding="utf-8")))
    rm = ROOT / "README.md"
    if rm.is_file():
        targets.append(("README.md", rm.read_text(encoding="utf-8")))
    vm = ROOT / "docs" / "VERIFICATION.md"
    if vm.is_file():
        targets.append(("docs/VERIFICATION.md", _extract_verification_ci_sections(vm.read_text(encoding="utf-8"))))
    cf = ROOT / "docs" / "CONFORMANCE.md"
    if cf.is_file():
        targets.append(("docs/CONFORMANCE.md", cf.read_text(encoding="utf-8")))
    ex = ROOT / "docs" / "EXPERIMENTS.md"
    if ex.is_file():
        targets.append(("docs/EXPERIMENTS.md", _extract_experiments_ci_sections(ex.read_text(encoding="utf-8"))))
    for label, txt in targets:
        check_hosted_runner_times_text(label, txt, errors)


def run_self_test() -> int:
    """Prove check_stream_hashes_metadata and hosted-runner time lint reject mismatches."""
    entries_9 = {f"tak233/s{i}/p0": {"bytes": 1} for i in range(9)}
    cases = [
        (
            "valid_manifest",
            {
                "generated_on": "universal | TAKC 2.3.3 / TAK-X v2.1 (TAKX Audio Codec 2.10.0)",
                "baseline_verified_against": "v2.1.1 (31a6b3b): 9/9 TAK 2.3.3 streams byte-identical",
                "entries": entries_9,
            },
            True,
        ),
        (
            "planted_version_mismatch",
            {
                "generated_on": "Windows AMD64 | TAKC 2.3.3 / TAK-X v2.1 (TAKX Audio Codec 2.8.0)",
                "baseline_verified_against": "v2.1.1 (31a6b3b): 9/9 TAK 2.3.3 streams byte-identical",
                "entries": entries_9,
            },
            False,
        ),
        (
            "planted_missing_version",
            {
                "generated_on": "universal | TAKC 2.3.3",
                "baseline_verified_against": "v2.1.1 (31a6b3b): 9/9 TAK 2.3.3 streams byte-identical",
                "entries": entries_9,
            },
            False,
        ),
        (
            "planted_tak233_count_mismatch",
            {
                "generated_on": "universal | TAKC 2.3.3 / TAK-X v2.1 (TAKX Audio Codec 2.10.0)",
                "baseline_verified_against": "v2.1.1 (31a6b3b): 30/30 TAK 2.3.3 streams byte-identical",
                "entries": entries_9,
            },
            False,
        ),
    ]
    passed = 0
    failed = 0
    with tempfile.TemporaryDirectory() as td:
        for label, payload, expect_ok in cases:
            p = Path(td) / f"{label}.json"
            p.write_text(json.dumps(payload), encoding="utf-8")
            errs: list[str] = []
            check_stream_hashes_metadata("2.10.0", p, errs)
            ok = (len(errs) == 0) if expect_ok else (len(errs) > 0)
            if ok:
                passed += 1
                print(f"  [PASS] {label} -> {'OK' if expect_ok else 'REJECTED: ' + errs[0]}")
            else:
                failed += 1
                print(f"  [FAIL] {label} -> expect_ok={expect_ok}, got errs={errs}", file=sys.stderr)

    time_cases = [
        ("time_ratio_ok", "Timing ratio vs v2.10.0: `-p4m` `1.4349x` encode, `0.9922x` decode.", True),
        ("time_fuzz_budget_ok", "Manual 30-min sharded fuzz_takx_encode (1800 s) and 601 s fuzz_takx_c_decode.", True),
        ("time_corpus_clip_ok", "Public Corpus Manifest (6 × 30.00 s CC0 excerpts = 180.00 s, CRC-24s, SHA-256s).", True),
        ("time_planted_compound_rejected", "Public Corpus Timing Ratio completed in 1h50m44s.", False),
        ("time_planted_ms_rejected", "NEON decode: 262.36 ms -> 110.61 ms (2.37x faster).", False),
        ("time_planted_cmp_rejected", "Elapsed: 118.80 s -> 126.09 s (-5.78%).", False),
        ("time_planted_single_sec_rejected", "Build finished in 136 s on ubuntu-24.04.", False),
        ("time_planted_min_rejected", "Build & Test max 15.40 min.", False),
        ("time_planted_slowest_rejected", "fuzz_takx_encode: max_rss_mb=666, max_slowest_s=133, 0 crashes.", False),
    ]
    for label, sample, expect_ok in time_cases:
        errs = []
        check_hosted_runner_times_text(label, sample, errs)
        ok = (len(errs) == 0) if expect_ok else (len(errs) > 0)
        if ok:
            passed += 1
            print(f"  [PASS] {label} -> {'OK' if expect_ok else 'REJECTED: ' + errs[0]}")
        else:
            failed += 1
            print(f"  [FAIL] {label} -> expect_ok={expect_ok}, got errs={errs}", file=sys.stderr)

    retired_cases = [
        ("retired_marker_clean_ok", "Windows x64 CI speed ratios: 0.20x / 0.22x vs FLAC 1.5.0 -8.", True),
        ("retired_marker_1352_rejected", "Parallel decoding reached 1,352.1x RT on the studio track.", False),
        ("retired_marker_180s_wav_rejected", "See column 180s WAV Decode (auto) for throughput.", False),
    ]
    for label, sample, expect_ok in retired_cases:
        errs = []
        check_retired_laptop_markers_text(label, sample, errs)
        ok = (len(errs) == 0) if expect_ok else (len(errs) > 0)
        if ok:
            passed += 1
            print(f"  [PASS] {label} -> {'OK' if expect_ok else 'REJECTED: ' + errs[0]}")
        else:
            failed += 1
            print(f"  [FAIL] {label} -> expect_ok={expect_ok}, got errs={errs}", file=sys.stderr)

    from bench_competitor_timing import _make_synthetic_doc, check_agreement

    ct_cases = [
        (
            "competitor_timing_5pct_ok",
            check_agreement(_make_synthetic_doc(), _make_synthetic_doc(scale=1.035), 5.0),
            lambda e: len(e) == 0,
        ),
        (
            "competitor_timing_planted_5_5pct_rejected",
            check_agreement(_make_synthetic_doc(), _make_synthetic_doc(scale=1.055), 5.0),
            lambda e: any("disagreement" in msg for msg in e),
        ),
        (
            "competitor_timing_planted_cpu_mismatch_rejected",
            check_agreement(_make_synthetic_doc(), _make_synthetic_doc(cpu_model="INTEL(R) XEON(R) PLATINUM 8573C"), 5.0),
            lambda e: any("cpu_model mismatch" in msg for msg in e),
        ),
    ]
    for label, errs, pred in ct_cases:
        if pred(errs):
            passed += 1
            print(f"  [PASS] {label} -> {'OK' if not errs else 'REJECTED: ' + errs[0]}")
        else:
            failed += 1
            print(f"  [FAIL] {label} -> got errs={errs}", file=sys.stderr)

    def _cl_heading_errs(
        ver: str,
        tag: str | None,
        text: str,
        *,
        is_published: bool = False,
        release_prep: bool = False,
        utc_today: str = "2026-12-21",
        tag_utc_date: str | None = None,
    ) -> list[str]:
        e: list[str] = []
        check_changelog_version_heading(
            ver,
            tag,
            text,
            e,
            is_published=is_published,
            release_prep=release_prep,
            utc_today=utc_today,
            tag_utc_date=tag_utc_date,
        )
        return e

    cl_cases = [
        (
            "changelog_undated_dev_ok",
            _cl_heading_errs("2.12.0", None, "## [2.12.0]\n\n[2.12.0]: https://example.com\n"),
            lambda e: len(e) == 0,
        ),
        (
            "changelog_dated_unpublished_dev_rejected",
            _cl_heading_errs("2.12.0", None, "## [2.12.0] - 2026-12-21\n\n[2.12.0]: https://example.com\n"),
            lambda e: any("has a date" in msg and "unpublished" in msg for msg in e),
        ),
        (
            "changelog_dated_published_dev_ok",
            _cl_heading_errs("2.11.1", None, "## [2.11.1] - 2026-12-20\n\n[2.11.1]: https://example.com\n", is_published=True),
            lambda e: len(e) == 0,
        ),
        (
            "changelog_undated_tag_rejected",
            _cl_heading_errs("2.12.0", "v2.12.0", "## [2.12.0]\n\n[2.12.0]: https://example.com\n"),
            lambda e: any("missing dated heading" in msg for msg in e),
        ),
        (
            "changelog_dated_tag_ok",
            _cl_heading_errs("2.12.0", "v2.12.0", "## [2.12.0] - 2026-12-21\n\n[2.12.0]: https://example.com\n"),
            lambda e: len(e) == 0,
        ),
        (
            "changelog_release_prep_today_ok",
            _cl_heading_errs(
                "2.12.0", None, "## [2.12.0] - 2026-12-21\n\n[2.12.0]: https://example.com\n", release_prep=True
            ),
            lambda e: len(e) == 0,
        ),
        (
            "changelog_release_prep_wrong_day_rejected",
            _cl_heading_errs(
                "2.12.0", None, "## [2.12.0] - 2026-12-20\n\n[2.12.0]: https://example.com\n", release_prep=True
            ),
            lambda e: any("expected UTC today" in msg for msg in e),
        ),
        (
            "changelog_release_prep_undated_rejected",
            _cl_heading_errs("2.12.0", None, "## [2.12.0]\n\n[2.12.0]: https://example.com\n", release_prep=True),
            lambda e: any("missing dated heading" in msg for msg in e),
        ),
        (
            "changelog_tag_uses_tag_utc_date_after_midnight_ok",
            _cl_heading_errs(
                "2.13.0",
                "v2.13.0",
                "## [2.13.0] - 2026-12-22\n\n[2.13.0]: https://example.com\n",
                utc_today="2026-12-23",
                tag_utc_date="2026-12-22",
            ),
            lambda e: len(e) == 0,
        ),
        (
            "changelog_tag_wrong_utc_date_rejected",
            _cl_heading_errs(
                "2.13.0",
                "v2.13.0",
                "## [2.13.0] - 2026-12-23\n\n[2.13.0]: https://example.com\n",
                utc_today="2026-12-23",
                tag_utc_date="2026-12-22",
            ),
            lambda e: any("tag v2.13.0 UTC date is 2026-12-22" in msg for msg in e),
        ),
    ]
    for label, errs, pred in cl_cases:
        if pred(errs):
            passed += 1
            print(f"  [PASS] {label} -> {'OK' if not errs else 'REJECTED: ' + errs[0]}")
        else:
            failed += 1
            print(f"  [FAIL] {label} -> got errs={errs}", file=sys.stderr)

    def _fresh_errs(ver: str, readme_txt: str, tv1: str, tv2: str) -> list[str]:
        e: list[str] = []
        check_readme_figure_freshness(
            ver,
            readme_txt,
            {"tool_versions": {"takc": tv1}},
            {"tool_versions": {"takc": tv2}},
            e,
        )
        return e

    rm_unexplained = (
        "### Encode & Decode Speed Ratios vs FLAC -8 and Reference TAK 2.3.3 (CI, Windows x64)\n"
        "Measured on older commit.\n"
        "<!-- COMPETITOR_TIMING_TABLE_END -->\n"
    )
    rm_explained = (
        "### Encode & Decode Speed Ratios vs FLAC -8 and Reference TAK 2.3.3 (CI, Windows x64)\n"
        "Measured on 2.11.1; encoder speed is unchanged from 2.11.1.\n"
        "<!-- COMPETITOR_TIMING_TABLE_END -->\n"
    )
    fresh_cases = [
        (
            "readme_freshness_current_version_ok",
            _fresh_errs("2.13.0", rm_unexplained, "TAKC 2.3.3 / TAK-X v2.1 (TAKX Audio Codec 2.13.0)", "TAKC 2.3.3 / TAK-X v2.1 (TAKX Audio Codec 2.13.0)"),
            lambda e: len(e) == 0,
        ),
        (
            "readme_freshness_older_unexplained_rejected",
            _fresh_errs("2.13.0", rm_unexplained, "TAKC 2.3.3 / TAK-X v2.1 (TAKX Audio Codec 2.11.1)", "TAKC 2.3.3 / TAK-X v2.1 (TAKX Audio Codec 2.11.1)"),
            lambda e: any("older than release 2.13.0" in msg for msg in e),
        ),
        (
            "readme_freshness_older_explained_ok",
            _fresh_errs("2.13.0", rm_explained, "TAKC 2.3.3 / TAK-X v2.1 (TAKX Audio Codec 2.11.1)", "TAKC 2.3.3 / TAK-X v2.1 (TAKX Audio Codec 2.11.1)"),
            lambda e: len(e) == 0,
        ),
    ]
    for label, errs, pred in fresh_cases:
        if pred(errs):
            passed += 1
            print(f"  [PASS] {label} -> {'OK' if not errs else 'REJECTED: ' + errs[0]}")
        else:
            failed += 1
            print(f"  [FAIL] {label} -> got errs={errs}", file=sys.stderr)
            print(f"  [FAIL] {label} -> got errs={errs}", file=sys.stderr)

    # Fuzz seed and corpus-replay count drift self-tests.
    sample_counts = {
        "seeds_by_target": {"takx": 5, "takxc": 5, "tak": 2, "io": 17, "tags": 17, "takx_encode": 30, "takx_c": 32},
        "total_seeds": 108,
        "replays_by_target": {"takx": 163, "takxc": 146, "tak": 17, "io": 136, "tags": 17, "takx_encode": 30, "takx_c": 195},
        "total_replays": 704,
    }
    valid_fuzz_readme = (
        "| `tests/fuzz/` + `tests/test_sanitizers.py` | `35` (`336` fuzz streams) + `704` corpus replays | CTest | "
        "7 libFuzzer targets with 108 committed seeds (30 encoder seeds, and 32 C-API/tag-rewrite seeds), "
        "deterministic corpus replay (`163`/`146`/`17`/`136`/`17`/`30`/`195`) |\n"
        "- **Fuzzing scope:** Seven libFuzzer targets with 108 committed regression, container, and encoder seeds.\n"
    )
    def _fuzz_errs(txt: str) -> list[str]:
        fe: list[str] = []
        check_fuzz_counts(txt, sample_counts, fe)
        return fe

    def _replay_log_errs(log_txt: str) -> list[str]:
        re_errs: list[str] = []
        check_ctest_fuzz_replay_log(log_txt, sample_counts, re_errs)
        return re_errs

    good_replay_log = "\n".join(
        f"    Start {i + 1}: fuzz_corpus_replay_{name}\nSUMMARY [fuzz_corpus_replay]: replayed={sample_counts['replays_by_target'][name]}"
        for i, name in enumerate(FUZZ_REPLAY_TARGETS)
    )
    bad_replay_log = good_replay_log.replace("replayed=195", "replayed=183")

    fuzz_cases = [
        ("fuzz_counts_valid_ok", _fuzz_errs(valid_fuzz_readme), lambda e: len(e) == 0),
        (
            "fuzz_counts_wrong_total_seeds_rejected",
            _fuzz_errs(valid_fuzz_readme.replace("with 108 committed seeds", "with 79 committed seeds")),
            lambda e: any("79" in m and "108" in m for m in e),
        ),
        (
            "fuzz_counts_wrong_scope_seeds_rejected",
            _fuzz_errs(valid_fuzz_readme.replace("with 108 committed regression", "with 69 committed regression")),
            lambda e: any("69" in m and "108" in m for m in e),
        ),
        (
            "fuzz_counts_wrong_replays_rejected",
            _fuzz_errs(valid_fuzz_readme.replace("`704` corpus replays", "`675` corpus replays").replace("/`195`)", "/`183`)")),
            lambda e: len(e) == 2 and any("675" in m for m in e) and any("183" in m for m in e),
        ),
        ("fuzz_counts_replay_log_ok", _replay_log_errs(good_replay_log), lambda e: len(e) == 0),
        (
            "fuzz_counts_replay_log_mismatch_rejected",
            _replay_log_errs(bad_replay_log),
            lambda e: any("183" in m and "195" in m for m in e),
        ),
    ]
    for label, errs, pred in fuzz_cases:
        if pred(errs):
            passed += 1
            print(f"  [PASS] {label} -> {'OK' if not errs else 'REJECTED: ' + errs[0]}")
        else:
            failed += 1
            print(f"  [FAIL] {label} -> got errs={errs}", file=sys.stderr)

    print(f"SUMMARY [check_docs_self_test]: PASS={passed}, FAIL={failed}, TOTAL={passed + failed}")
    return 0 if failed == 0 else 1


def tag_exists_locally(tag: str) -> bool:
    """Return True iff git tag `tag` exists in the local repository."""
    try:
        proc = subprocess.run(
            ["git", "tag", "-l", tag],
            cwd=str(ROOT),
            capture_output=True,
            text=True,
            check=False,
        )
        return proc.returncode == 0 and tag in proc.stdout.splitlines()
    except OSError:
        return False


def git_tag_utc_date(tag: str) -> str | None:
    """Return the UTC 'YYYY-MM-DD' date of git tag `tag`, or None if absent locally."""
    try:
        proc = subprocess.run(
            ["git", "for-each-ref", "--format=%(creatordate:unix)", f"refs/tags/{tag}"],
            cwd=str(ROOT),
            capture_output=True,
            text=True,
            check=False,
        )
        if proc.returncode != 0:
            return None
        raw = proc.stdout.strip()
        if not raw or not raw.isdigit():
            return None
        return datetime.fromtimestamp(int(raw), tz=timezone.utc).strftime("%Y-%m-%d")
    except OSError:
        return None


_FRESHNESS_EXPLANATION_RE = re.compile(
    r"\b(unchanged from|unchanged since|byte-identical|no codec change|no encoder/decoder change|carry-over)\b",
    re.IGNORECASE,
)


def _parse_semver_tuple(ver_str: str) -> tuple[int, int, int] | None:
    m = re.match(r"^v?(\d+)\.(\d+)\.(\d+)$", ver_str.strip())
    if not m:
        return None
    return (int(m.group(1)), int(m.group(2)), int(m.group(3)))


def _extract_takx_doc_version(doc: dict) -> str | None:
    tv = doc.get("tool_versions")
    if not isinstance(tv, dict):
        return None
    takc_s = str(tv.get("takc", ""))
    m = re.search(r"TAKX Audio Codec\s+(\d+\.\d+\.\d+)", takc_s)
    return m.group(1) if m else None


def check_readme_figure_freshness(
    ver: str,
    readme_text: str,
    comp_doc1: dict,
    comp_doc2: dict,
    errors: list[str],
) -> None:
    """Fail if archived competitor timing figures are older than `ver` unless README explains why."""
    target_sv = _parse_semver_tuple(ver)
    if target_sv is None:
        return
    start_hdr = "### Encode & Decode Speed Ratios"
    end_marker = "<!-- COMPETITOR_TIMING_TABLE_END -->"
    i0 = readme_text.find(start_hdr)
    i1 = readme_text.find(end_marker)
    section = readme_text[i0 : i1 + len(end_marker)] if (i0 >= 0 and i1 > i0) else readme_text
    for idx, doc in ((1, comp_doc1), (2, comp_doc2)):
        meas_ver = _extract_takx_doc_version(doc)
        if not meas_ver:
            continue
        meas_sv = _parse_semver_tuple(meas_ver)
        if meas_sv is not None and meas_sv < target_sv:
            has_ver = meas_ver in section
            has_reason = bool(_FRESHNESS_EXPLANATION_RE.search(section))
            if not (has_ver and has_reason):
                errors.append(
                    f"README.md competitor timing run{idx} figures are from {meas_ver}, older than release {ver}, "
                    f"without naming {meas_ver} and explaining why they still apply"
                )


def check_changelog_version_heading(
    ver: str,
    tag: str | None,
    changelog: str,
    errors: list[str],
    *,
    is_published: bool = False,
    release_prep: bool = False,
    utc_today: str | None = None,
    tag_utc_date: str | None = None,
) -> None:
    """Reject dates on unpublished versions in dev mode; require dated heading matching tag UTC date or release-prep UTC today."""
    dated_m = re.search(rf"^## \[{re.escape(ver)}\] - (\d{{4}}-\d{{2}}-\d{{2}})\s*$", changelog, re.MULTILINE)
    undated_m = re.search(rf"^## \[{re.escape(ver)}\]\s*$", changelog, re.MULTILINE)
    if tag is not None or release_prep:
        ctx = f"tag {tag}" if tag is not None else "release-prep"
        if not dated_m:
            errors.append(f"CHANGELOG.md missing dated heading '## [{ver}] - YYYY-MM-DD' for {ctx}")
        elif tag is not None and tag_utc_date is not None:
            if dated_m.group(1) != tag_utc_date:
                errors.append(
                    f"CHANGELOG.md date mismatch for [{ver}]: "
                    f"changelog has {dated_m.group(1)}, tag {tag} UTC date is {tag_utc_date}"
                )
        elif release_prep and tag is None and not is_published:
            today = utc_today or datetime.now(timezone.utc).strftime("%Y-%m-%d")
            if dated_m.group(1) != today:
                errors.append(
                    f"CHANGELOG.md date mismatch for release-prep [{ver}]: "
                    f"changelog has {dated_m.group(1)}, expected UTC today {today}"
                )
    elif is_published:
        if not dated_m:
            errors.append(f"CHANGELOG.md missing dated heading '## [{ver}] - YYYY-MM-DD' for published version {ver}")
    else:
        if dated_m:
            errors.append(
                f"CHANGELOG.md has a date '{dated_m.group(1)}' on unpublished version [{ver}]; "
                f"leave '## [{ver}]' undated until the release-prep commit"
            )
        elif not undated_m:
            errors.append(f"CHANGELOG.md missing undated heading '## [{ver}]' for unpublished version [{ver}]")
    if not re.search(rf"^\[{re.escape(ver)}\]:\s*https://", changelog, re.MULTILINE):
        errors.append(f"CHANGELOG.md missing bottom compare link '[{ver}]: ...'")


def check_versions(tag: str | None, errors: list[str], *, release_prep: bool = False) -> str:
    vhpp = (ROOT / "include" / "takx" / "version.hpp").read_text(encoding="utf-8")
    maj = re.search(r"#define\s+TAKX_VERSION_MAJOR\s+(\d+)", vhpp)
    mino = re.search(r"#define\s+TAKX_VERSION_MINOR\s+(\d+)", vhpp)
    pat = re.search(r"#define\s+TAKX_VERSION_PATCH\s+(\d+)", vhpp)
    vstr = re.search(r'#define\s+TAKX_VERSION_STRING\s+"([^"]+)"', vhpp)
    if not (maj and mino and pat and vstr):
        errors.append("include/takx/version.hpp missing version macros")
        return ""
    ver = f"{maj.group(1)}.{mino.group(1)}.{pat.group(1)}"
    if vstr.group(1) != ver:
        errors.append(f"version.hpp TAKX_VERSION_STRING ({vstr.group(1)}) != {ver}")

    cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    if 'include/takx/version.hpp' not in cmake:
        errors.append("CMakeLists.txt does not read version from include/takx/version.hpp")

    readme = (ROOT / "README.md").read_text(encoding="utf-8")
    badge_m = re.search(r"Version:\s*([0-9]+\.[0-9]+\.[0-9]+)", readme)
    if not badge_m or badge_m.group(1) != ver:
        errors.append(f"README.md version badge ({badge_m.group(1) if badge_m else 'missing'}) != {ver}")
    badge_url = f"Version-{ver}-"
    if badge_url not in readme:
        errors.append(f"README.md shields.io badge URL missing '{badge_url}'")

    changelog = (ROOT / "CHANGELOG.md").read_text(encoding="utf-8")
    check_changelog_version_heading(
        ver,
        tag,
        changelog,
        errors,
        is_published=tag_exists_locally(f"v{ver}"),
        release_prep=release_prep,
        tag_utc_date=git_tag_utc_date(tag) if tag is not None else None,
    )

    if tag is not None:
        expected_tag = f"v{ver}"
        if tag != expected_tag:
            errors.append(f"Release tag '{tag}' does not match version.hpp '{expected_tag}'")
    check_stream_hashes_metadata(ver, ROOT / "tests" / "conformance" / "stream_hashes.json", errors)
    return ver


def check_table_math(
    label: str,
    rows: list[list[str]],
    pcm_bytes: int,
    decimals: int,
    ref_name_match: str,
    flac_name_match: str,
    errors: list[str],
) -> dict[str, int]:
    parsed: list[tuple[str, int, str, str, str]] = []
    ref_pct = None
    flac_pct = None
    for cells in rows:
        codec = strip_md(cells[0])
        b = parse_int_cell(cells[1])
        ratio_s = strip_md(cells[2])
        vs_ref_s = strip_md(cells[3])
        vs_flac_s = strip_md(cells[4])
        pct = 100.0 * b / pcm_bytes
        if codec == ref_name_match:
            ref_pct = pct
        if codec == flac_name_match:
            flac_pct = pct
        parsed.append((codec, b, ratio_s, vs_ref_s, vs_flac_s))

    if ref_pct is None:
        errors.append(f"{label}: reference row '{ref_name_match}' not found")
        return {}
    if flac_pct is None:
        errors.append(f"{label}: FLAC row '{flac_name_match}' not found")
        return {}

    byte_map: dict[str, int] = {}
    for codec, b, ratio_s, vs_ref_s, vs_flac_s in parsed:
        byte_map[codec] = b
        pct = 100.0 * b / pcm_bytes
        exp_ratio = f"{pct:.{decimals}f}%"
        dr = pct - ref_pct
        df = pct - flac_pct
        exp_ref = f"{0.0:.{decimals}f} pp" if abs(dr) < 1e-12 else f"{dr:+.{decimals}f} pp"
        exp_flac = f"{0.0:.{decimals}f} pp" if abs(df) < 1e-12 else f"{df:+.{decimals}f} pp"
        if ratio_s != exp_ratio:
            errors.append(f"{label} [{codec}]: ratio '{ratio_s}' != expected '{exp_ratio}'")
        if vs_ref_s != exp_ref:
            errors.append(f"{label} [{codec}]: vsRef '{vs_ref_s}' != expected '{exp_ref}'")
        if vs_flac_s != exp_flac:
            errors.append(f"{label} [{codec}]: vsFLAC '{vs_flac_s}' != expected '{exp_flac}'")
    return byte_map


def check_benchmarks(errors: list[str]) -> None:
    readme = (ROOT / "README.md").read_text(encoding="utf-8")
    exp = (ROOT / "docs" / "EXPERIMENTS.md").read_text(encoding="utf-8")
    studio_json = json.loads((ROOT / "docs" / "assets" / "benchmark_studio.json").read_text(encoding="utf-8"))
    if int(studio_json.get("pcm_bytes", -1)) != 22_842_000:
        errors.append("benchmark_studio.json pcm_bytes != 22842000")
    if not studio_json.get("rows"):
        errors.append("benchmark_studio.json missing rows")

    t1 = parse_table_after(readme, "### 1. Reproducible Synthetic Corpus")
    t1_bytes = check_table_math(
        "README Historical Table 1",
        t1,
        pcm_bytes=3_730_860,
        decimals=2,
        ref_name_match="Reference TAK 2.3.3 -p4m",
        flac_name_match="FLAC -8 (FFmpeg)",
        errors=errors,
    )
    syn_json_path = ROOT / "docs" / "assets" / "benchmark_synthetic.json"
    if not syn_json_path.is_file():
        errors.append("Missing docs/assets/benchmark_synthetic.json")
    else:
        syn_json = json.loads(syn_json_path.read_text(encoding="utf-8"))
        syn_corpus = syn_json.get("corpus")
        if not isinstance(syn_corpus, dict) or "versions" not in syn_json:
            errors.append("benchmark_synthetic.json must use tools/benchmark.py --json schema (versions + corpus)")
        else:
            syn_bytes = {r["codec"]: int(r["bytes"]) for r in syn_corpus["rows"]}
            if int(syn_corpus["pcm_bytes"]) != 3_730_860:
                errors.append("benchmark_synthetic.json corpus.pcm_bytes != 3730860")
            if t1_bytes != syn_bytes:
                errors.append("README Historical Table 1 rows/bytes differ from docs/assets/benchmark_synthetic.json")

    t3 = parse_table_after(readme, "### 2. Extended Mastering")
    ext_json_path = ROOT / "docs" / "assets" / "benchmark_extended.json"
    if not ext_json_path.is_file():
        errors.append("Missing docs/assets/benchmark_extended.json")
    else:
        ext_json = json.loads(ext_json_path.read_text(encoding="utf-8"))
        ext_sec = ext_json.get("extended")
        if not isinstance(ext_sec, dict) or "versions" not in ext_json:
            errors.append("benchmark_extended.json must use tools/benchmark.py --json schema (versions + extended)")
        else:
            exp_ext: list[list[str]] = []
            for r in ext_sec["rows"]:
                pcm_b = int(r["pcm_bytes"])
                def _fmt_cell(b_key: str, st_key: str | None) -> str:
                    b_val = r.get(b_key)
                    if b_val is not None:
                        pct_s = f"{100.0 * int(b_val) / pcm_b:.2f}%"
                        if st_key and r.get(st_key) and r[st_key] != pct_s:
                            errors.append(
                                f"benchmark_extended.json [{r['format']}] {st_key}='{r[st_key]}' != expected '{pct_s}'"
                            )
                        return pct_s
                    return str(r.get(st_key, "Unsupported")) if st_key else "Unsupported"

                exp_ext.append([
                    r["format"],
                    _fmt_cell("takx_p2_bytes", None),
                    _fmt_cell("takx_p4_bytes", None),
                    _fmt_cell("wavpack_bytes", "wavpack_status"),
                    _fmt_cell("flac_bytes", "flac_status"),
                    _fmt_cell("tak233_bytes", "tak233_status"),
                ])
            got_ext = [[strip_md(c) for c in row] for row in t3]
            if got_ext != exp_ext:
                errors.append("README Table 3 rows differ from docs/assets/benchmark_extended.json")

    e01 = parse_table_after(exp, "## E001")
    e01_ours = sum(int(strip_md(r[1]).replace(" ", "")) for r in e01)
    e01_ref = sum(int(strip_md(r[2]).replace(" ", "")) for r in e01)
    if e01_ours != 723_972 or e01_ref != 575_581:
        errors.append(f"EXPERIMENTS.md E001 column sums ({e01_ours}, {e01_ref}) != expected (723972, 575581)")
    e01_pct = f"{100.0 * (e01_ours - e01_ref) / e01_ref:.1f}%"
    e01_sec = exp[exp.find("## E001") : exp.find("## E002")]
    if f"**{e01_pct}" not in e01_sec:
        errors.append(f"EXPERIMENTS.md E001 total percentage mismatch (expected {e01_pct})")

    e08 = parse_table_after(exp, "## E008")
    e08_data = [r for r in e08 if strip_md(r[0]).lower() != "total"]
    e08_tot = [r for r in e08 if strip_md(r[0]).lower() == "total"]
    if len(e08_tot) != 1:
        errors.append("EXPERIMENTS.md E008 missing total row")
    else:
        b_sum = sum(int(strip_md(r[1]).replace(" ", "")) for r in e08_data)
        a_sum = sum(int(strip_md(r[2]).replace(" ", "")) for r in e08_data)
        r_sum = sum(int(strip_md(r[4]).replace(" ", "")) for r in e08_data)
        tr = e08_tot[0]
        got_b = int(strip_md(tr[1]).replace(" ", ""))
        got_a = int(strip_md(tr[2]).replace(" ", ""))
        got_r = int(strip_md(tr[4]).replace(" ", ""))
        if (got_b, got_a, got_r) != (b_sum, a_sum, r_sum):
            errors.append(
                f"EXPERIMENTS.md E008 total row ({got_b}, {got_a}, {got_r}) != column sums ({b_sum}, {a_sum}, {r_sum})"
            )
        exp_delta = f"{100.0 * (a_sum - b_sum) / b_sum:+.1f}%"
        exp_vs_ref = f"{100.0 * (a_sum - r_sum) / r_sum:+.1f}%"
        if strip_md(tr[3]) != exp_delta:
            errors.append(f"EXPERIMENTS.md E008 total delta '{strip_md(tr[3])}' != expected '{exp_delta}'")
        if strip_md(tr[5]) != exp_vs_ref:
            errors.append(f"EXPERIMENTS.md E008 total vs-official '{strip_md(tr[5])}' != expected '{exp_vs_ref}'")

    e10 = parse_table_after(exp, "## E010")
    check_table_math(
        "EXPERIMENTS.md E010",
        e10,
        pcm_bytes=22_842_000,
        decimals=3,
        ref_name_match="Reference TAK 2.3.3 -p4m",
        flac_name_match="FLAC -8",
        errors=errors,
    )


def check_public_benchmark(errors: list[str]) -> None:
    json_path = ROOT / "docs" / "assets" / "benchmark_public.json"
    if not json_path.is_file():
        errors.append("Missing docs/assets/benchmark_public.json")
        return
    try:
        doc = json.loads(json_path.read_text(encoding="utf-8"))
    except Exception as exc:
        errors.append(f"Invalid JSON in docs/assets/benchmark_public.json: {exc}")
        return

    from bench_public import check_preset_monotonicity, load_manifest, render_table_markdown

    _, manifest_sha = load_manifest(ROOT / "tools" / "public_corpus.json")
    if doc.get("verified_bit_exact") is not True:
        errors.append("docs/assets/benchmark_public.json missing verified_bit_exact=true")
    if int(doc.get("pcm_bytes", -1)) != 50_904_000:
        errors.append(f"docs/assets/benchmark_public.json pcm_bytes ({doc.get('pcm_bytes')}) != 50904000")
    if doc.get("corpus_manifest_sha256") != manifest_sha:
        errors.append(
            "docs/assets/benchmark_public.json corpus_manifest_sha256 does not match tools/public_corpus.json"
        )
    for v in check_preset_monotonicity(doc):
        errors.append(f"docs/assets/benchmark_public.json monotonicity violation: {v}")

    expected_md = render_table_markdown(doc).replace("\r\n", "\n").strip()
    readme = (ROOT / "README.md").read_text(encoding="utf-8").replace("\r\n", "\n")
    start_marker = "<!-- PUBLIC_BENCH_TABLE_START -->"
    end_marker = "<!-- PUBLIC_BENCH_TABLE_END -->"
    i0 = readme.find(start_marker)
    i1 = readme.find(end_marker)
    if i0 < 0 or i1 < 0 or i1 < i0:
        errors.append(f"README.md missing {start_marker} / {end_marker} markers for public benchmark table")
        return

    actual_md = readme[i0 + len(start_marker) : i1].strip()
    if actual_md != expected_md:
        errors.append(
            "README.md public corpus benchmark table differs from docs/assets/benchmark_public.json; "
            "run `python tools/bench_public.py --update-readme docs/assets/benchmark_public.json README.md`"
        )

    pub_rows = parse_table_after(readme, "### Public Reproducible Corpus")
    check_table_math(
        "README Public Corpus",
        pub_rows,
        pcm_bytes=50_904_000,
        decimals=2,
        ref_name_match="Reference TAK 2.3.3 -p4m",
        flac_name_match="FLAC 1.5.0 -8",
        errors=errors,
    )


def check_public_benchmark_v2(errors: list[str]) -> None:
    json_path = ROOT / "docs" / "assets" / "benchmark_public_v2.json"
    if not json_path.is_file():
        errors.append("Missing docs/assets/benchmark_public_v2.json")
        return
    try:
        doc = json.loads(json_path.read_text(encoding="utf-8"))
    except Exception as exc:
        errors.append(f"Invalid JSON in docs/assets/benchmark_public_v2.json: {exc}")
        return

    from bench_public import check_preset_monotonicity, load_manifest, render_table_markdown

    manifest_v2, manifest_sha = load_manifest(ROOT / "tools" / "public_corpus_v2.json")
    n_tracks = len(manifest_v2.get("tracks", []))
    if int(doc.get("schema_version", -1)) != 2:
        errors.append(f"docs/assets/benchmark_public_v2.json schema_version ({doc.get('schema_version')}) != 2")
    if doc.get("verified_bit_exact") is not True:
        errors.append("docs/assets/benchmark_public_v2.json missing verified_bit_exact=true")
    if int(doc.get("pcm_bytes", -1)) != 93_840_000:
        errors.append(f"docs/assets/benchmark_public_v2.json pcm_bytes ({doc.get('pcm_bytes')}) != 93840000")
    if int(doc.get("int_pcm_bytes", -1)) != 90_000_000:
        errors.append(f"docs/assets/benchmark_public_v2.json int_pcm_bytes ({doc.get('int_pcm_bytes')}) != 90000000")
    if doc.get("corpus_manifest_sha256") != manifest_sha:
        errors.append(
            "docs/assets/benchmark_public_v2.json corpus_manifest_sha256 does not match tools/public_corpus_v2.json"
        )
    for v in check_preset_monotonicity(doc):
        errors.append(f"docs/assets/benchmark_public_v2.json monotonicity violation: {v}")

    for r in doc.get("rows", []):
        key = r.get("key", "")
        if key.startswith("takx_"):
            if r.get("all_supported") is not True or int(r.get("supported_tracks", -1)) != n_tracks:
                errors.append(
                    f"docs/assets/benchmark_public_v2.json {key} must support all {n_tracks} tracks "
                    f"(got {r.get('supported_tracks')}/{r.get('total_tracks')})"
                )

    expected_md = render_table_markdown(doc).replace("\r\n", "\n").strip()
    readme = (ROOT / "README.md").read_text(encoding="utf-8").replace("\r\n", "\n")
    start_marker = "<!-- PUBLIC_BENCH_V2_TABLE_START -->"
    end_marker = "<!-- PUBLIC_BENCH_V2_TABLE_END -->"
    i0 = readme.find(start_marker)
    i1 = readme.find(end_marker)
    if i0 < 0 or i1 < 0 or i1 < i0:
        errors.append(f"README.md missing {start_marker} / {end_marker} markers for public v2 benchmark table")
        return

    actual_md = readme[i0 + len(start_marker) : i1].strip()
    if actual_md != expected_md:
        errors.append(
            "README.md public corpus v2 benchmark table differs from docs/assets/benchmark_public_v2.json; "
            "run `python tools/bench_public.py --update-readme-v2 docs/assets/benchmark_public_v2.json README.md`"
        )


RETIRED_LAPTOP_SPEED_MARKERS = ("1,352", "1,718 ms", "180s WAV Decode", "Studio Music Corpus (8 Tracks")


def check_retired_laptop_markers_text(label: str, text: str, errors: list[str]) -> None:
    for marker in RETIRED_LAPTOP_SPEED_MARKERS:
        if marker in text:
            errors.append(f"{label}: contains retired 2.1.0 laptop speed marker {marker!r}")


def check_competitor_timing(errors: list[str], ver: str = "") -> None:
    p1 = ROOT / "docs" / "assets" / "competitor_timing_win64_run1.json"
    p2 = ROOT / "docs" / "assets" / "competitor_timing_win64_run2.json"
    for p in (p1, p2):
        if not p.is_file():
            errors.append(f"Missing {p.relative_to(ROOT)}")
            return
    try:
        doc1 = json.loads(p1.read_text(encoding="utf-8"))
        doc2 = json.loads(p2.read_text(encoding="utf-8"))
    except Exception as exc:
        errors.append(f"Invalid JSON in competitor timing archive: {exc}")
        return

    from bench_competitor_timing import check_agreement, render_table_markdown, specs_for_schema
    from bench_public import load_manifest

    _, manifest_sha = load_manifest(ROOT / "tools" / "public_corpus.json")
    svs: list[int] = []
    for idx, doc in ((1, doc1), (2, doc2)):
        sv = doc.get("schema_version", -1)
        if not isinstance(sv, int) or sv not in (1, 2):
            errors.append(f"competitor_timing_win64_run{idx}.json schema_version ({sv!r}) not in (1, 2)")
        else:
            svs.append(sv)
        if doc.get("verified_bit_exact") is not True:
            errors.append(f"competitor_timing_win64_run{idx}.json missing verified_bit_exact=true")
        if not str(doc.get("commit", "")).strip():
            errors.append(f"competitor_timing_win64_run{idx}.json missing commit")
        if not str(doc.get("cpu_model", "")).strip():
            errors.append(f"competitor_timing_win64_run{idx}.json missing cpu_model")
        if doc.get("manifest_sha256") != manifest_sha:
            errors.append(
                f"competitor_timing_win64_run{idx}.json manifest_sha256 does not match tools/public_corpus.json"
            )
    if len(svs) != 2 or svs[0] != svs[1]:
        errors.append(
            f"competitor timing schema_version mismatch: run1={doc1.get('schema_version')!r} "
            f"vs run2={doc2.get('schema_version')!r}"
        )
        return
    codec_order, ratio_specs = specs_for_schema(svs[0])
    if doc1.get("commit") != doc2.get("commit"):
        errors.append(
            f"competitor timing commit mismatch: run1={doc1.get('commit')!r} vs run2={doc2.get('commit')!r}"
        )
    for msg in check_agreement(doc1, doc2, max_diff_pct=5.0):
        errors.append(f"competitor timing agreement: {msg}")

    c1 = doc1.get("codecs", {})
    c2 = doc2.get("codecs", {})
    for ck in codec_order:
        if ck not in c1 or ck not in c2:
            errors.append(f"competitor timing missing codec {ck!r}")
            continue
        b1 = int(c1[ck].get("total_bytes", -1))
        b2 = int(c2[ck].get("total_bytes", -2))
        if b1 <= 0 or b1 != b2:
            errors.append(f"competitor timing byte mismatch for {ck}: run1={b1} vs run2={b2}")

    r1 = doc1.get("ratios", {})
    r2 = doc2.get("ratios", {})
    for rkey, _tk, _ck, _tl, _cl in ratio_specs:
        if rkey not in r1 or rkey not in r2:
            errors.append(f"competitor timing missing ratio {rkey!r}")
            continue
        for field in ("encode_ratio", "decode_ratio"):
            v1 = r1[rkey].get(field)
            v2 = r2[rkey].get(field)
            if not isinstance(v1, (int, float)) or not isinstance(v2, (int, float)) or v1 <= 0.0 or v2 <= 0.0:
                errors.append(f"competitor timing invalid ratio {rkey}.{field}: run1={v1!r} run2={v2!r}")

    readme = (ROOT / "README.md").read_text(encoding="utf-8").replace("\r\n", "\n")
    check_retired_laptop_markers_text("README.md", readme, errors)
    start_marker = "<!-- COMPETITOR_TIMING_TABLE_START -->"
    end_marker = "<!-- COMPETITOR_TIMING_TABLE_END -->"
    i0 = readme.find(start_marker)
    i1 = readme.find(end_marker)
    if i0 < 0 or i1 < 0 or i1 < i0:
        errors.append(f"README.md missing {start_marker} / {end_marker} markers for competitor timing table")
        return
    expected_md = render_table_markdown(doc1, doc2).replace("\r\n", "\n").strip()
    actual_md = readme[i0 + len(start_marker) : i1].strip()
    if actual_md != expected_md:
        errors.append(
            "README.md competitor timing table differs from docs/assets/competitor_timing_win64_run{1,2}.json; "
            "run `python tools/bench_competitor_timing.py --render-table ...`"
        )
    cpu_model_1 = str(doc1.get("cpu_model", "")).strip()
    if cpu_model_1 and cpu_model_1 not in actual_md:
        errors.append(f"README.md competitor timing table does not name cpu_model {cpu_model_1!r}")
    if ver:
        check_readme_figure_freshness(ver, readme, doc1, doc2, errors)


def check_spdx(errors: list[str]) -> None:
    scan_roots = ["include", "src", "tests", "tools", "examples", "cmake"]
    exts = {".hpp", ".cpp", ".h", ".c", ".py", ".sh", ".in"}
    files: list[Path] = [ROOT / "CMakeLists.txt"]
    for sub in scan_roots:
        base = ROOT / sub
        if not base.exists():
            continue
        for p in sorted(base.rglob("*")):
            if p.is_file() and (p.suffix in exts or p.name == "CMakeLists.txt"):
                files.append(p)

    for p in files:
        head = p.read_text(encoding="utf-8", errors="replace")[:500]
        if "SPDX-License-Identifier:" not in head:
            errors.append(f"Missing SPDX-License-Identifier header: {p.relative_to(ROOT)}")
        if "Copyright" not in head:
            errors.append(f"Missing Copyright header: {p.relative_to(ROOT)}")


def read_spdx(path: Path) -> str | None:
    head = path.read_text(encoding="utf-8", errors="replace")[:400]
    m = re.search(r"SPDX-License-Identifier:\s*([^\s]+)", head)
    return m.group(1) if m else None


def check_mit_library_purity(errors: list[str]) -> None:
    mit_dirs = [ROOT / "include" / "takx", ROOT / "src" / "takx", ROOT / "include" / "tak_io", ROOT / "src" / "io"]
    include_root = ROOT / "include"
    visited: set[Path] = set()
    queue: list[tuple[Path, str]] = []

    for d in mit_dirs:
        if not d.exists():
            continue
        for p in sorted(d.rglob("*")):
            if p.is_file() and p.suffix in {".hpp", ".cpp", ".h", ".c"}:
                queue.append((p.resolve(), str(p.relative_to(ROOT))))

    inc_re = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.MULTILINE)
    while queue:
        cur, origin = queue.pop(0)
        if cur in visited:
            continue
        visited.add(cur)
        spdx = read_spdx(cur)
        if spdx != "MIT":
            errors.append(
                f"MIT library purity violation: {cur.relative_to(ROOT)} (reached from {origin}) has SPDX '{spdx}', expected 'MIT'"
            )
        rel_str = str(cur.relative_to(ROOT)).replace("\\", "/")
        if rel_str.startswith("include/tak_decoder/") or rel_str.startswith("include/tak_encoder/"):
            errors.append(
                f"MIT library directory boundary violation: {rel_str} (reached from {origin}) lies under LGPL header tree"
            )
        text = cur.read_text(encoding="utf-8", errors="replace")
        for m in inc_re.finditer(text):
            inc = m.group(1)
            for cand in (cur.parent / inc, include_root / inc):
                if cand.is_file():
                    queue.append((cand.resolve(), f"{origin} -> {inc}"))
                    break

    cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    for tgt in ("takx_core", "takx_shared", "tak_io"):
        for m in re.finditer(rf"target_link_libraries\(\s*{tgt}\b[^)]*\)", cmake, re.DOTALL):
            block = m.group(0)
            for forbidden in ("takenc_core", "takdec_core"):
                if forbidden in block:
                    errors.append(f"CMakeLists.txt links MIT target '{tgt}' against LGPL target '{forbidden}'")


def _parse_cpp_3d_array(path: Path, var_name: str, d0: int, d1: int, d2: int) -> list[list[list[int]]]:
    txt = path.read_text(encoding="utf-8")
    m = re.search(rf"{var_name}\s*\[{d0}\]\s*\[{d1}\]\s*\[{d2}\]\s*=\s*\{{", txt)
    if not m:
        raise ValueError(f"Could not find {var_name}[{d0}][{d1}][{d2}] in {path}")
    start = m.end() - 1
    depth = 0
    end = -1
    for i in range(start, len(txt)):
        c = txt[i]
        if c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                end = i + 1
                break
    body = re.sub(r"//.*", "", txt[start:end])
    body = re.sub(r"/\*.*?\*/", "", body, flags=re.S)
    nums = [int(x) for x in re.findall(r"\d+", body)]
    if len(nums) != d0 * d1 * d2:
        raise ValueError(f"{var_name} in {path}: expected {d0*d1*d2} values, found {len(nums)}")
    out: list[list[list[int]]] = []
    idx = 0
    for _ in range(d0):
        mat: list[list[int]] = []
        for _ in range(d1):
            mat.append(nums[idx : idx + d2])
            idx += d2
        out.append(mat)
    return out


def check_rans_tables(errors: list[str]) -> None:
    json_path = ROOT / "docs" / "takx_rans_tables.json"
    if not json_path.is_file():
        errors.append("Missing normative table file docs/takx_rans_tables.json")
        return
    raw = json_path.read_bytes()
    actual_sha = hashlib.sha256(raw).hexdigest()
    doc = json.loads(raw.decode("utf-8"))

    spec_text = (ROOT / "docs" / "TAKX_FORMAT.md").read_text(encoding="utf-8")
    if actual_sha not in spec_text:
        errors.append(f"docs/TAKX_FORMAT.md does not cite docs/takx_rans_tables.json SHA-256 ({actual_sha})")

    ref_dec = (ROOT / "tests" / "reference_decoder.py").read_text(encoding="utf-8")
    if actual_sha not in ref_dec:
        errors.append(f"tests/reference_decoder.py K_TABLES_SHA256 does not match {actual_sha}")

    # Search for kParamGgdFreqs and kFastGgdFreqs under include/takx/
    param_header = None
    fast_header = None
    for p in sorted((ROOT / "include" / "takx").glob("*.hpp")):
        txt = p.read_text(encoding="utf-8")
        if "kParamGgdFreqs[4][16][45]" in txt:
            param_header = p
        if "kFastGgdFreqs[8][24][25]" in txt:
            fast_header = p
    if param_header is None:
        errors.append("Could not locate kParamGgdFreqs[4][16][45] under include/takx/")
    else:
        hdr_param = _parse_cpp_3d_array(param_header, "kParamGgdFreqs", 4, 16, 45)
        if doc["kParamGgdFreqs"]["values"] != hdr_param:
            errors.append(f"docs/takx_rans_tables.json kParamGgdFreqs differs from {param_header.relative_to(ROOT)}")
    if fast_header is None:
        errors.append("Could not locate kFastGgdFreqs[8][24][25] under include/takx/")
    else:
        hdr_fast = _parse_cpp_3d_array(fast_header, "kFastGgdFreqs", 8, 24, 25)
        if doc["kFastGgdFreqs"]["values"] != hdr_fast:
            errors.append(f"docs/takx_rans_tables.json kFastGgdFreqs differs from {fast_header.relative_to(ROOT)}")


def check_coverage(errors: list[str]) -> None:
    cov_path = ROOT / "docs" / "assets" / "coverage_summary.json"
    if not cov_path.is_file():
        errors.append("Missing docs/assets/coverage_summary.json")
        return
    cov = json.loads(cov_path.read_text(encoding="utf-8"))
    metrics = ("lines", "functions", "regions", "branches")

    comps = cov.get("components", [])
    totals = cov.get("totals", {})
    if sum(int(c["files"]) for c in comps) != int(totals.get("files", -1)):
        errors.append("coverage_summary.json component file counts do not sum to totals.files")
    for m in metrics:
        c_cov = sum(int(c[m]["covered"]) for c in comps)
        c_tot = sum(int(c[m]["count"]) for c in comps)
        if (c_cov, c_tot) != (int(totals[m]["covered"]), int(totals[m]["count"])):
            errors.append(f"coverage_summary.json {m} component sums ({c_cov}/{c_tot}) != totals")

    def fmt_cell(obj: dict) -> str:
        c = int(obj["covered"])
        n = int(obj["count"])
        pct = 100.0 * c / n if n else 0.0
        return f"{pct:.2f}% ({c:,}/{n:,})"

    readme = (ROOT / "README.md").read_text(encoding="utf-8")
    rows = parse_table_after(readme, "### Source-Based Code Coverage")
    expected_rows: list[list[str]] = []
    for c in comps:
        lic = "LGPL-2.1+" if "LGPL" in c["license"] else c["license"]
        expected_rows.append(
            [f"{c['component']} ({lic})", str(int(c["files"]))] + [fmt_cell(c[m]) for m in metrics]
        )
    expected_rows.append(
        ["Total (include/ + src/)", str(int(totals["files"]))] + [fmt_cell(totals[m]) for m in metrics]
    )
    got_rows = [[strip_md(cell) for cell in row] for row in rows]
    if got_rows != expected_rows:
        errors.append("README.md Source-Based Code Coverage table differs from docs/assets/coverage_summary.json")


def check_line_endings(errors: list[str]) -> None:
    try:
        out = subprocess.check_output(["git", "ls-files", "--eol"], cwd=str(ROOT), text=True)
    except Exception as exc:
        errors.append(f"check_line_endings failed to run git ls-files --eol: {exc}")
        return
    bad = [line.split("\t", 1)[1] for line in out.splitlines() if "i/crlf" in line]
    if bad:
        errors.append(f"CRLF line endings found in git index ({len(bad)} file(s)): {', '.join(bad[:10])}")


def check_promotional_phrases(errors: list[str]) -> None:
    banned = [
        "zero heap allocs!",
        "Ultra-fast",
        "ultra-fast",
        "100% bit-exact with AVX2!",
        "zero weight memory traffic!",
        "huge speedup",
        "zero loss!",
        "100% backwards-compatible",
        "zero serial dependency!",
        "zero warmup loss!",
        "fast & accurate!",
    ]
    scan_roots = ["include", "src"]
    for sub in scan_roots:
        base = ROOT / sub
        if not base.exists():
            continue
        for p in sorted(base.rglob("*")):
            if p.is_file() and p.suffix in {".hpp", ".cpp", ".h", ".c"}:
                txt = p.read_text(encoding="utf-8", errors="replace")
                for phrase in banned:
                    if phrase in txt:
                        errors.append(f"Banned promotional phrase '{phrase}' in {p.relative_to(ROOT)}")


def check_takx_no_libm_transcendentals(errors: list[str]) -> None:
    """Fail if any TAK-X header/source calls a platform-dependent libm transcendental."""
    allowlist: dict[str, set[str]] = {}
    trans_re = re.compile(
        r"\b(?:std::)?(sin|cos|tan|asin|acos|atan|atan2|sinh|cosh|tanh|asinh|acosh|atanh|"
        r"exp|exp2|expm1|log|log2|log10|log1p|pow|cbrt|hypot|erf|erfc|tgamma|lgamma|fma)[fl]?\s*\("
    )
    for sub in ("include/takx", "src/takx"):
        base = ROOT / sub
        if not base.exists():
            continue
        for p in sorted(base.rglob("*")):
            if not (p.is_file() and p.suffix in {".hpp", ".h", ".cpp", ".cc", ".c"}):
                continue
            rel = str(p.relative_to(ROOT)).replace("\\", "/")
            txt = p.read_text(encoding="utf-8", errors="replace")
            # Strip comments while preserving 1-based line numbers
            txt = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), txt, flags=re.S)
            allowed = allowlist.get(rel, set())
            for lineno, raw_line in enumerate(txt.splitlines(), 1):
                code = raw_line.split("//", 1)[0]
                for m in trans_re.finditer(code):
                    fn = m.group(1)
                    if fn not in allowed:
                        errors.append(
                            f"Forbidden libm transcendental '{m.group(0).strip()}' in {rel}:{lineno}; "
                            "use takx::det::* in include/takx/det_math.hpp"
                        )


def check_takx_no_unstable_sort(errors: list[str]) -> None:
    """Fail if any TAK-X header/source calls unstable std::sort/partial_sort/nth_element."""
    allowlist: dict[str, set[str]] = {}
    sort_re = re.compile(r"\bstd::(sort|partial_sort|nth_element)\s*\(")
    for sub in ("include/takx", "src/takx"):
        base = ROOT / sub
        if not base.exists():
            continue
        for p in sorted(base.rglob("*")):
            if not (p.is_file() and p.suffix in {".hpp", ".h", ".cpp", ".cc", ".c"}):
                continue
            rel = str(p.relative_to(ROOT)).replace("\\", "/")
            txt = p.read_text(encoding="utf-8", errors="replace")
            txt = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), txt, flags=re.S)
            allowed = allowlist.get(rel, set())
            for lineno, raw_line in enumerate(txt.splitlines(), 1):
                code = raw_line.split("//", 1)[0]
                for m in sort_re.finditer(code):
                    fn = m.group(1)
                    if fn not in allowed:
                        errors.append(
                            f"Forbidden unstable sort 'std::{fn}' in {rel}:{lineno}; "
                            "use std::stable_sort with deterministic tie-breaking"
                        )


def check_stream_hashes_no_overrides(errors: list[str]) -> None:
    path = ROOT / "tests" / "conformance" / "stream_hashes.json"
    if not path.is_file():
        errors.append("Missing tests/conformance/stream_hashes.json")
        return
    raw = path.read_text(encoding="utf-8")
    if "platform_overrides" in raw:
        errors.append("tests/conformance/stream_hashes.json must not contain per-OS 'platform_overrides'")


def check_fuzz_harness_licenses(errors: list[str]) -> None:
    cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    seen: dict[str, str] = {}
    for m in re.finditer(
        r"takx_add_(?:fuzz_replay|libfuzzer)\(\s*[^\s]+\s+(tests/fuzz/[^\s]+)\s+\"([^\"]+)\"\s*\)",
        cmake,
    ):
        src_rel, libs = m.group(1), m.group(2)
        expected = "LGPL-2.1-or-later" if ("takdec_core" in libs or "takenc_core" in libs) else "MIT"
        if src_rel in seen and seen[src_rel] != expected:
            errors.append(f"Conflicting link license expectations for fuzz harness {src_rel}")
            continue
        seen[src_rel] = expected
        spdx = read_spdx(ROOT / src_rel)
        if spdx != expected:
            errors.append(f"Fuzz harness {src_rel} links '{libs}' -> expected SPDX '{expected}', got '{spdx}'")


FUZZ_REPLAY_TARGETS = ("takx", "takxc", "tak", "io", "tags", "takx_encode", "takx_c")


def _count_files_recursive(path: Path) -> int:
    if not path.is_dir():
        return 1 if path.is_file() else 0
    return sum(1 for p in path.rglob("*") if p.is_file())


def compute_fuzz_counts(root: Path) -> dict:
    """Compute committed fuzz seed counts and CTest corpus-replay counts directly from the repo."""
    corpus_root = root / "tests" / "fuzz" / "corpus"
    seeds_by_target: dict[str, int] = {}
    for target in FUZZ_REPLAY_TARGETS:
        seeds_by_target[target] = _count_files_recursive(corpus_root / target)
    total_seeds = sum(seeds_by_target.values())

    cmake_text = (root / "CMakeLists.txt").read_text(encoding="utf-8")
    replays_by_target: dict[str, int] = {}
    for target in FUZZ_REPLAY_TARGETS:
        m = re.search(
            rf"add_test\(\s*NAME\s+fuzz_corpus_replay_{re.escape(target)}\b(.*?)\)",
            cmake_text,
            re.DOTALL,
        )
        if not m:
            raise ValueError(f"CMakeLists.txt missing add_test(NAME fuzz_corpus_replay_{target} ...)")
        rels = re.findall(r"\$\{CMAKE_CURRENT_SOURCE_DIR\}/([^\s)]+)", m.group(1))
        replays_by_target[target] = sum(_count_files_recursive(root / rel) for rel in rels)
    total_replays = sum(replays_by_target.values())
    return {
        "seeds_by_target": seeds_by_target,
        "total_seeds": total_seeds,
        "replays_by_target": replays_by_target,
        "total_replays": total_replays,
    }


def _expected_replay_tuple(counts: dict) -> str:
    return "/".join(f"`{counts['replays_by_target'][t]}`" for t in FUZZ_REPLAY_TARGETS)


def check_fuzz_counts(readme: str, counts: dict, errors: list[str]) -> None:
    """Assert README fuzz seed and corpus-replay counts match the repository tree and CMakeLists.txt."""
    exp_replays = counts["total_replays"]
    exp_seeds = counts["total_seeds"]
    exp_enc = counts["seeds_by_target"]["takx_encode"]
    exp_c = counts["seeds_by_target"]["takx_c"]
    exp_tuple = _expected_replay_tuple(counts)

    m_rep = re.search(r"`(\d+)`\s+corpus replays", readme)
    if not m_rep:
        errors.append("README.md missing '`N` corpus replays' count")
    elif int(m_rep.group(1)) != exp_replays:
        errors.append(f"README.md corpus replays count ({m_rep.group(1)}) != repo total ({exp_replays})")

    m_seeds = re.search(r"with\s+(\d+)\s+committed seeds\b", readme)
    if not m_seeds:
        errors.append("README.md missing 'with N committed seeds' count")
    elif int(m_seeds.group(1)) != exp_seeds:
        errors.append(f"README.md committed seeds count ({m_seeds.group(1)}) != repo total ({exp_seeds})")

    m_enc = re.search(r"(\d+)\s+encoder seeds\b", readme)
    if not m_enc:
        errors.append("README.md missing 'N encoder seeds' count")
    elif int(m_enc.group(1)) != exp_enc:
        errors.append(f"README.md encoder seeds count ({m_enc.group(1)}) != takx_encode ({exp_enc})")

    m_c = re.search(r"and\s+(\d+)\s+C-API/tag-rewrite seeds\b", readme)
    if not m_c:
        errors.append("README.md missing 'and N C-API/tag-rewrite seeds' count")
    elif int(m_c.group(1)) != exp_c:
        errors.append(f"README.md C-API/tag-rewrite seeds count ({m_c.group(1)}) != takx_c ({exp_c})")

    m_tup = re.search(r"deterministic corpus replay \((`\d+`(?:/`\d+`){6})\)", readme)
    if not m_tup:
        errors.append("README.md missing deterministic corpus replay 7-target tuple")
    elif m_tup.group(1) != exp_tuple:
        errors.append(f"README.md deterministic corpus replay tuple ({m_tup.group(1)}) != expected ({exp_tuple})")

    m_scope = re.search(r"with\s+(\d+)\s+committed regression,", readme)
    if not m_scope:
        errors.append("README.md Limitations missing 'with N committed regression,' seed count")
    elif int(m_scope.group(1)) != exp_seeds:
        errors.append(f"README.md Limitations committed seeds count ({m_scope.group(1)}) != repo total ({exp_seeds})")


def update_readme_fuzz_counts(readme_path: Path, counts: dict) -> None:
    """Update README.md fuzz seed and corpus-replay counts directly from computed repo counts."""
    txt = readme_path.read_text(encoding="utf-8")
    exp_replays = counts["total_replays"]
    exp_seeds = counts["total_seeds"]
    exp_enc = counts["seeds_by_target"]["takx_encode"]
    exp_c = counts["seeds_by_target"]["takx_c"]
    exp_tuple = _expected_replay_tuple(counts)

    txt = re.sub(r"`\d+`(\s+corpus replays)", rf"`{exp_replays}`\1", txt, count=1)
    txt = re.sub(r"(with\s+)\d+(\s+committed seeds\b)", rf"\g<1>{exp_seeds}\2", txt, count=1)
    txt = re.sub(r"\d+(\s+encoder seeds\b)", rf"{exp_enc}\1", txt, count=1)
    txt = re.sub(r"(and\s+)\d+(\s+C-API/tag-rewrite seeds\b)", rf"\g<1>{exp_c}\2", txt, count=1)
    txt = re.sub(
        r"(deterministic corpus replay \()`\d+`(?:/`\d+`){6}(\))",
        rf"\g<1>{exp_tuple}\2",
        txt,
        count=1,
    )
    txt = re.sub(r"(with\s+)\d+(\s+committed regression,)", rf"\g<1>{exp_seeds}\2", txt, count=1)
    readme_path.write_text(txt, encoding="utf-8")


def parse_ctest_fuzz_replay_log(log_text: str) -> dict[str, int]:
    """Parse CTest -V output to extract replayed counts for each fuzz_corpus_replay_* target."""
    observed: dict[str, int] = {}
    cur_target: str | None = None
    for ln in log_text.splitlines():
        ms = re.search(r"Start\s+\d+:\s+fuzz_corpus_replay_(\w+)\b", ln)
        if ms:
            cur_target = ms.group(1)
            continue
        if cur_target is not None:
            mc = re.search(r"SUMMARY \[fuzz_corpus_replay\]:\s*replayed=(\d+)", ln)
            if mc:
                observed[cur_target] = int(mc.group(1))
                cur_target = None
    return observed


def check_ctest_fuzz_replay_log(log_text: str, counts: dict, errors: list[str]) -> None:
    """Assert every fuzz_corpus_replay_* target ran in CTest and matched computed repo counts."""
    observed = parse_ctest_fuzz_replay_log(log_text)
    for target in FUZZ_REPLAY_TARGETS:
        exp = counts["replays_by_target"][target]
        if target not in observed:
            errors.append(f"CTest replay log missing SUMMARY for fuzz_corpus_replay_{target}")
        elif observed[target] != exp:
            errors.append(
                f"CTest fuzz_corpus_replay_{target} replayed {observed[target]} != repo expected {exp}"
            )


def run_subcheck(cmd: list[str], label: str, errors: list[str]) -> None:
    proc = subprocess.run(cmd, cwd=str(ROOT), capture_output=True, text=True)
    if proc.returncode != 0:
        errors.append(f"{label} failed (exit {proc.returncode}): {(proc.stdout + proc.stderr).strip()}")


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify docs, version, benchmark math, charts, fixtures, and SPDX headers.")
    parser.add_argument("--tag", help="Optional git tag (e.g. v2.1.1) to assert matches version.hpp.")
    parser.add_argument("--release-prep", action="store_true", help="Require current unpublished version in CHANGELOG.md to carry UTC today's date.")
    parser.add_argument("--update-fuzz-counts", action="store_true", help="Regenerate README.md fuzz seed and replay counts from the repository.")
    parser.add_argument("--verify-replay-log", type=Path, help="Verify a CTest -V log's fuzz_corpus_replay_* counts against the repo and README.md.")
    parser.add_argument("--self-test", action="store_true", help="Run self-tests proving metadata/version checks reject mismatches.")
    args = parser.parse_args()

    if args.self_test:
        return run_self_test()

    fuzz_counts = compute_fuzz_counts(ROOT)
    if args.update_fuzz_counts:
        update_readme_fuzz_counts(ROOT / "README.md", fuzz_counts)
        print(
            f"UPDATED README.md fuzz counts: total_seeds={fuzz_counts['total_seeds']}, "
            f"total_replays={fuzz_counts['total_replays']}, replays={fuzz_counts['replays_by_target']}"
        )
        return 0

    errors: list[str] = []
    if args.verify_replay_log:
        if not args.verify_replay_log.is_file():
            print(f"FAIL [check_docs]: replay log not found: {args.verify_replay_log}", file=sys.stderr)
            return 1
        check_ctest_fuzz_replay_log(args.verify_replay_log.read_text(encoding="utf-8", errors="replace"), fuzz_counts, errors)
        check_fuzz_counts((ROOT / "README.md").read_text(encoding="utf-8"), fuzz_counts, errors)
        if errors:
            for e in errors:
                print(f"  - {e}", file=sys.stderr)
            return 1
        print(
            f"PASS [check_docs]: live CTest replay counts ({fuzz_counts['total_replays']}) match repo and README.md."
        )
        return 0

    ver = check_versions(args.tag, errors, release_prep=args.release_prep)
    check_fuzz_counts((ROOT / "README.md").read_text(encoding="utf-8"), fuzz_counts, errors)
    check_benchmarks(errors)
    check_public_benchmark(errors)
    check_public_benchmark_v2(errors)
    check_competitor_timing(errors, ver=ver)
    check_coverage(errors)
    check_spdx(errors)
    check_mit_library_purity(errors)
    check_takx_no_libm_transcendentals(errors)
    check_takx_no_unstable_sort(errors)
    check_stream_hashes_no_overrides(errors)
    check_fuzz_harness_licenses(errors)
    check_rans_tables(errors)
    check_line_endings(errors)
    check_promotional_phrases(errors)
    check_no_hosted_runner_times(errors)
    run_subcheck([sys.executable, "tools/generate_chart.py", "--check"], "generate_chart --check", errors)
    run_subcheck([sys.executable, "tests/generate_fixture_wavs.py", "--check"], "generate_fixture_wavs --check", errors)
    run_subcheck(
        [sys.executable, "tools/bench_public.py", "--validate-manifest"],
        "bench_public --validate-manifest",
        errors,
    )
    run_subcheck(
        [sys.executable, "tools/bench_public.py", "--manifest", "tools/public_corpus_v2.json", "--validate-manifest"],
        "bench_public_v2 --validate-manifest",
        errors,
    )

    if errors:
        print(f"FAIL [check_docs]: {len(errors)} issue(s) found:")
        for e in errors:
            print(f"  - {e}")
        return 1

    print(
        f"PASS [check_docs]: version={ver}, fuzz counts ({fuzz_counts['total_seeds']} seeds / {fuzz_counts['total_replays']} replays), "
        "benchmark math, public benchmark, coverage, charts, MIT fixtures, SPDX headers, "
        "deterministic TAK-X math hygiene, stream_hashes uniformity, fuzz licenses, and MIT library purity all verified."
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
