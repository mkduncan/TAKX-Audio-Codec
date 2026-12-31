#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Enforce 100% corpus-replay llvm-cov branch coverage on takx_rewrite_tags.

Every uncovered branch outcome must match an explicit audited infeasible size-cap
entry with a written justification; all other uncovered branches fail the gate.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import sys

FUNC_NAME = "takx_rewrite_tags"  # also the start of takx_rewrite_tags_sized and their body, takx_rewrite_tags_map
FUNC_STARTS = (
    "takx_status takx_rewrite_tags_map(",
    "TAKX_API takx_status takx_rewrite_tags(",
    "TAKX_API takx_status takx_rewrite_tags_sized(",
)
SHOW_BRANCH_RE = re.compile(r"Branch\s+\((\d+):(\d+)\):\s*\[True:\s*(\d+),\s*False:\s*(\d+)\]")
SHOW_LINE_RE = re.compile(r"^\s*(\d+)\|")

# Explicit audited infeasible branch outcomes inside takx_rewrite_tags.
# Each entry is (direction, snippet_substring, written_reason).
AUDITED_UNCOVERED_BRANCHES: tuple[tuple[str, str, str], ...] = (
    (
        "FALSE-only",
        "tags_payload.size()) > kMaxFrameChunkBytes",
        "64 MiB serialized tag-chunk cap (kMaxFrameChunkBytes = 64 MiB); fuzz_takx_c_decode caps input at 1 MiB and emits <= ~3 KiB of tags.",
    ),
    (
        "FALSE-only",
        "seek_entries.size() >= static_cast<size_t>(kMaxSeekTableEntries)",
        "11,184,808-frame seek-table cap (kMaxSeekTableEntries); requires >= 279.6 MiB of valid audio frames, infeasible in a <= 1 MiB fuzz input.",
    ),
)


def parse_branches_from_export(export_json: dict, src_path: pathlib.Path) -> list[dict]:
    """Extract branches inside takx_rewrite_tags from `llvm-cov export` JSON."""
    src_lines = src_path.read_text(encoding="utf-8", errors="replace").splitlines() if src_path.is_file() else []
    branches: list[dict] = []
    for entry in export_json.get("data", []):
        for fn in entry.get("functions", []):
            if FUNC_NAME in fn.get("name", ""):
                for br in fn.get("branches", []):
                    # llvm-cov branch tuple: [l1, c1, l2, c2, true_cnt, false_cnt, file_id, exp_file_id, kind]
                    if len(br) >= 6:
                        l1, c1, true_cnt, false_cnt = int(br[0]), int(br[1]), int(br[4]), int(br[5])
                        snippet = src_lines[l1 - 1].strip() if 1 <= l1 <= len(src_lines) else ""
                        branches.append(
                            {
                                "line": l1,
                                "col": c1,
                                "true": true_cnt,
                                "false": false_cnt,
                                "snippet": snippet,
                            }
                        )
    return branches


def parse_branches_from_show(show_text: str, src_path: pathlib.Path, spans: list[tuple[int, int]]) -> list[dict]:
    """Fallback parser for `llvm-cov show --show-branches=count` text."""
    src_lines = src_path.read_text(encoding="utf-8", errors="replace").splitlines() if src_path.is_file() else []
    branches: list[dict] = []
    cur_line = 0
    for ln in show_text.splitlines():
        lm = SHOW_LINE_RE.match(ln)
        if lm:
            cur_line = int(lm.group(1))
            continue
        bm = SHOW_BRANCH_RE.search(ln)
        if bm:
            bl, bc, tc, fc = int(bm.group(1)), int(bm.group(2)), int(bm.group(3)), int(bm.group(4))
            eff = bl if bl > 0 else cur_line
            if any(start <= eff <= end for start, end in spans):
                snippet = src_lines[eff - 1].strip() if 1 <= eff <= len(src_lines) else ""
                branches.append({"line": eff, "col": bc, "true": tc, "false": fc, "snippet": snippet})
    return branches


def _match_audited(
    direction: str,
    snippet: str,
    audited: tuple[tuple[str, str, str], ...],
) -> tuple[int, str] | None:
    """Return (index, reason) if (direction, snippet) uniquely matches an audited entry."""
    hits = [(idx, reason) for idx, (adir, needle, reason) in enumerate(audited) if adir == direction and needle in snippet]
    if len(hits) == 1:
        return hits[0]
    return None


def evaluate(
    *,
    branches: list[dict],
    audited: tuple[tuple[str, str, str], ...] = AUDITED_UNCOVERED_BRANCHES,
) -> tuple[bool, str]:
    """Return (passed, report_text). Fails if total_b == 0 or any unexpected branch is uncovered."""
    total_b = len(branches) * 2
    if total_b == 0:
        return False, f"FAIL: no llvm-cov branches extracted for {FUNC_NAME}."

    cov_b = 0
    audited_missed: list[str] = []
    unexpected_missed: list[str] = []
    used_audited_indices: set[int] = set()

    def record_miss(direction: str, br: dict, counts_str: str) -> None:
        m = _match_audited(direction, br["snippet"], audited)
        if m is not None and m[0] not in used_audited_indices:
            used_audited_indices.add(m[0])
            audited_missed.append(
                f"  [AUDITED] L{br['line']}:{br['col']} {direction} ({counts_str}): {br['snippet']} -- {m[1]}"
            )
        else:
            extra = " (duplicate audited match)" if m is not None else ""
            unexpected_missed.append(
                f"  [UNEXPECTED] L{br['line']}:{br['col']} {direction} ({counts_str}): {br['snippet']}{extra}"
            )

    for br in branches:
        counts_str = f"T={br['true']}, F={br['false']}"
        if br["true"] > 0:
            cov_b += 1
        else:
            record_miss("FALSE-only", br, counts_str)
        if br["false"] > 0:
            cov_b += 1
        else:
            record_miss("TRUE-only", br, counts_str)

    pct = 100.0 * cov_b / total_b
    lines = [
        f"{FUNC_NAME} corpus-replay llvm-cov branches: {cov_b}/{total_b} ({pct:.2f}%, audited={len(audited_missed)}, unexpected={len(unexpected_missed)})",
    ]
    if audited_missed:
        lines.append(f"{FUNC_NAME} audited infeasible branch outcomes ({len(audited_missed)}):")
        lines.extend(audited_missed)
    if unexpected_missed:
        lines.append(f"{FUNC_NAME} unexpected uncovered branch outcomes ({len(unexpected_missed)}):")
        lines.extend(unexpected_missed)
    if not audited_missed and not unexpected_missed:
        lines.append(f"{FUNC_NAME} uncovered branch outcomes (0): (none)")

    if unexpected_missed:
        lines.append(
            f"FAIL: {len(unexpected_missed)} unexpected uncovered branch outcome(s) in {FUNC_NAME}."
        )
        return False, "\n".join(lines)

    if audited_missed:
        lines.append(
            f"PASS: all reachable branches covered ({cov_b}/{total_b}); "
            f"{len(audited_missed)} audited infeasible size-cap outcome(s) documented above."
        )
    else:
        lines.append(f"PASS: 100.00% branch coverage achieved ({cov_b}/{total_b}).")
    return True, "\n".join(lines)


def find_func_spans(src_path: pathlib.Path) -> list[tuple[int, int]]:
    """Locate start/end line numbers of the functions in FUNC_STARTS in src/takx/takx_c.cpp."""
    lines = src_path.read_text(encoding="utf-8", errors="replace").splitlines()
    spans: list[tuple[int, int]] = []
    for needle in FUNC_STARTS:
        starts = [idx for idx, ln in enumerate(lines, start=1) if ln.strip().startswith(needle)]
        if len(starts) != 1:
            raise SystemExit(f"FAIL: found {len(starts)} definitions of `{needle}...` in {src_path}, expected 1")
        spans.append(find_body_span(lines, starts[0]))
    return spans


def find_body_span(lines: list[str], start: int) -> tuple[int, int]:
    depth = 0
    opened = False
    for idx in range(start, len(lines) + 1):
        for ch in lines[idx - 1]:
            if ch == "{":
                depth += 1
                opened = True
            elif ch == "}":
                depth -= 1
                if opened and depth == 0:
                    return (start, idx)
    return (start, len(lines))


def run_self_test() -> int:
    passed = 0
    cases: list[tuple[str, bool, str]] = []

    def br(line: int, col: int, t: int, f: int, snip: str = "if (cond)") -> dict:
        return {"line": line, "col": col, "true": t, "false": f, "snippet": snip}

    cap_tags = "if (static_cast<uint64_t>(tags_payload.size()) > kMaxFrameChunkBytes) {"
    cap_seek = "if (seek_entries.size() >= static_cast<size_t>(kMaxSeekTableEntries)) {"

    # 1. All branches covered -> pass with 100.00%
    b_all = [br(1150, 5, 3, 2, "if (a)"), br(1160, 5, 1, 4, cap_tags), br(1260, 5, 2, 9, cap_seek)]
    ok1, r1 = evaluate(branches=b_all)
    cases.append(("all_covered_pass", ok1 and "100.00%" in r1 and "PASS:" in r1, r1))

    # 2. Exact 2 audited caps missed (FALSE-only) -> pass with written reasons printed
    b_aud = [
        br(1145, 17, 0, 113, cap_tags),
        br(1265, 25, 0, 299, cap_seek),
        br(1180, 9, 4, 7, "if (other)"),
    ]
    ok2, r2 = evaluate(branches=b_aud)
    cases.append(
        (
            "exact_two_audited_caps_pass_with_reasons",
            ok2
            and "PASS:" in r2
            and "64 MiB serialized tag-chunk cap" in r2
            and "11,184,808-frame seek-table cap" in r2
            and "[AUDITED]" in r2,
            r2,
        )
    )

    # 3. Single unlisted uncovered branch -> fail
    b_unlisted = [
        br(1145, 17, 0, 113, cap_tags),
        br(1200, 13, 1, 0, "if (unexpected_cond)"),
    ]
    ok3, r3 = evaluate(branches=b_unlisted)
    cases.append(("unlisted_uncovered_fail", (not ok3) and "FAIL:" in r3 and "[UNEXPECTED]" in r3 and "unexpected_cond" in r3, r3))

    # 4. Wrong direction on audited snippet (TRUE-only instead of FALSE-only) -> fail
    b_wrong_dir = [br(1145, 17, 5, 0, cap_tags)]
    ok4, r4 = evaluate(branches=b_wrong_dir)
    cases.append(("wrong_direction_on_audited_fail", (not ok4) and "FAIL:" in r4 and "[UNEXPECTED]" in r4, r4))

    # 5. Duplicate audited match on two separate branches -> second is rejected
    b_dup = [br(1145, 17, 0, 10, cap_tags), br(1146, 17, 0, 10, cap_tags)]
    ok5, r5 = evaluate(branches=b_dup)
    cases.append(("duplicate_audited_match_fail", (not ok5) and "duplicate audited match" in r5, r5))

    # 6. Zero branches extracted -> fail
    ok6, r6 = evaluate(branches=[])
    cases.append(("zero_branches_fail", (not ok6) and "no llvm-cov branches" in r6, r6))

    # 7. Export JSON parser extracts only takx_rewrite_tags branches
    export_doc = {
        "data": [
            {
                "functions": [
                    {
                        "name": "other_fn",
                        "branches": [[10, 5, 10, 12, 1, 0, 0, 0, 0]],
                    },
                    {
                        "name": FUNC_NAME,
                        "branches": [[1145, 17, 1145, 65, 0, 113, 0, 0, 0]],
                    },
                ]
            }
        ]
    }
    parsed_exp = parse_branches_from_export(export_doc, pathlib.Path("src/takx/takx_c.cpp"))
    cases.append(
        (
            "parse_export_json_ok",
            len(parsed_exp) == 1
            and parsed_exp[0]["line"] == 1145
            and parsed_exp[0]["true"] == 0
            and parsed_exp[0]["false"] == 113,
            str(parsed_exp),
        )
    )

    # 8. Show text parser respects start/end line span
    show_sample = (
        "   10|     5|  if (outside) {\n"
        "  ------------------\n"
        "  |  Branch (10:7): [True: 1, False: 0]\n"
        "  ------------------\n"
        " 1145|   113|  if (static_cast<uint64_t>(tags_payload.size()) > kMaxFrameChunkBytes) {\n"
        "  ------------------\n"
        "  |  Branch (1145:17): [True: 0, False: 113]\n"
        "  ------------------\n"
    )
    parsed_show = parse_branches_from_show(show_sample, pathlib.Path("src/takx/takx_c.cpp"), [(1125, 1290)])
    cases.append(
        (
            "parse_show_text_span_ok",
            len(parsed_show) == 1
            and parsed_show[0]["line"] == 1145
            and parsed_show[0]["col"] == 17
            and parsed_show[0]["true"] == 0
            and parsed_show[0]["false"] == 113,
            str(parsed_show),
        )
    )

    # 9. The three functions are found in the source, one after the other
    root = pathlib.Path(__file__).resolve().parent.parent
    spans = find_func_spans(root / "src" / "takx" / "takx_c.cpp")
    cases.append(
        ("three_functions_found", len(spans) == 3 and all(a[1] < b[0] and a[0] < a[1] for a, b in zip(spans, spans[1:])), str(spans))
    )

    failed = 0
    for name, ok, msg in cases:
        if ok:
            passed += 1
            print(f"  [PASS] {name}")
        else:
            failed += 1
            print(f"  [FAIL] {name}: {msg}", file=sys.stderr)
    print(f"SUMMARY [check_tag_rewriter_fuzz_cov_self_test]: PASS={passed}, FAIL={failed}, TOTAL={passed + failed}")
    return 0 if failed == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--cov-json", type=pathlib.Path)
    ap.add_argument("--cov-show", type=pathlib.Path)
    ap.add_argument("--src", type=pathlib.Path, default=pathlib.Path("src/takx/takx_c.cpp"))
    ap.add_argument("--out", type=pathlib.Path)
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    if not args.cov_json and not args.cov_show:
        print("ERROR: at least one of --cov-json or --cov-show is required", file=sys.stderr)
        return 2

    branches: list[dict] = []
    if args.cov_json and args.cov_json.is_file():
        export_doc = json.loads(args.cov_json.read_text(encoding="utf-8"))
        branches = parse_branches_from_export(export_doc, args.src)
    if not branches and args.cov_show and args.cov_show.is_file():
        branches = parse_branches_from_show(
            args.cov_show.read_text(encoding="utf-8", errors="replace"), args.src, find_func_spans(args.src)
        )

    ok, report = evaluate(branches=branches)
    print(report)
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(report + "\n", encoding="utf-8")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
