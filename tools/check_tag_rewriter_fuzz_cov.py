#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Check takx_rewrite_tags libFuzzer sanitizer PCs and corpus-replay llvm-cov branch coverage."""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import sys

FUNC_NAME = "takx_rewrite_tags"
COVERED_FUNC_RE = re.compile(
    r"COVERED_FUNC:\s*hits:\s*\d+\s+edges:\s*(\d+)/(\d+)\s+" + FUNC_NAME + r"(?:\s|$)"
)
SHOW_BRANCH_RE = re.compile(r"Branch\s+\((\d+):(\d+)\):\s*\[True:\s*(\d+),\s*False:\s*(\d+)\]")
SHOW_LINE_RE = re.compile(r"^\s*(\d+)\|")


def parse_fuzz_log_edges(log_text: str) -> tuple[int, int] | None:
    """Return (covered_edges, total_edges) for takx_rewrite_tags from libFuzzer -print_coverage=1 output."""
    match = None
    for m in COVERED_FUNC_RE.finditer(log_text):
        match = (int(m.group(1)), int(m.group(2)))
    return match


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


def parse_branches_from_show(show_text: str, src_path: pathlib.Path, start_line: int, end_line: int) -> list[dict]:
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
            if start_line <= eff <= end_line:
                snippet = src_lines[eff - 1].strip() if 1 <= eff <= len(src_lines) else ""
                branches.append({"line": eff, "col": bc, "true": tc, "false": fc, "snippet": snippet})
    return branches


def evaluate(
    *,
    edges: tuple[int, int] | None,
    branches: list[dict],
    pc_audit_nonempty: bool,
    min_edges: int = 180,
    min_branch_pct: float = 90.0,
) -> tuple[bool, str]:
    """Return (passed, report_text)."""
    if edges is None:
        return False, f"ERROR: '{FUNC_NAME}' COVERED_FUNC line not found in libFuzzer log."
    cov_e, tot_e = edges
    total_b = len(branches) * 2
    cov_b = 0
    uncovered: list[str] = []
    for br in branches:
        if br["true"] > 0:
            cov_b += 1
        else:
            uncovered.append(f"  L{br['line']}:{br['col']} FALSE-only (T=0, F={br['false']}): {br['snippet']}")
        if br["false"] > 0:
            cov_b += 1
        else:
            uncovered.append(f"  L{br['line']}:{br['col']} TRUE-only  (T={br['true']}, F=0): {br['snippet']}")

    pct = (100.0 * cov_b / total_b) if total_b > 0 else 0.0
    lines = [
        f"{FUNC_NAME} sanitizer edges: {cov_e}/{tot_e} (floor={min_edges})",
        f"{FUNC_NAME} corpus-replay llvm-cov branches: {cov_b}/{total_b} ({pct:.2f}%, floor={min_branch_pct:.2f}%)",
        f"{FUNC_NAME} uncovered branch outcomes ({len(uncovered)}):",
        *(uncovered if uncovered else ["  (none)"]),
    ]

    if cov_e >= min_edges:
        lines.append(f"PASS: sanitizer edge floor met ({cov_e}/{tot_e} >= {min_edges}).")
        return True, "\n".join(lines)
    if total_b > 0 and pct >= min_branch_pct and pc_audit_nonempty:
        lines.append(
            f"PASS (fallback): sanitizer edges {cov_e}/{tot_e} < {min_edges} with PC audit present, "
            f"and corpus-replay branch coverage {pct:.2f}% >= {min_branch_pct:.2f}%."
        )
        return True, "\n".join(lines)

    reasons = []
    if cov_e < min_edges:
        reasons.append(f"edges {cov_e}/{tot_e} < {min_edges}")
    if total_b == 0:
        reasons.append("no llvm-cov branches extracted")
    elif pct < min_branch_pct:
        reasons.append(f"branch coverage {pct:.2f}% < {min_branch_pct:.2f}%")
    if not pc_audit_nonempty:
        reasons.append("PC audit file is missing or empty")
    lines.append("FAIL: " + "; ".join(reasons))
    return False, "\n".join(lines)


def find_func_span(src_path: pathlib.Path) -> tuple[int, int]:
    """Locate start/end line numbers of takx_rewrite_tags in src/takx/takx_c.cpp."""
    lines = src_path.read_text(encoding="utf-8", errors="replace").splitlines()
    start = 0
    for idx, ln in enumerate(lines, start=1):
        if "TAKX_API takx_status takx_rewrite_tags(" in ln:
            start = idx
            break
    if start == 0:
        return (1, len(lines))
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
    cases = []

    def br(line: int, col: int, t: int, f: int, snip: str = "if (cond)") -> dict:
        return {"line": line, "col": col, "true": t, "false": f, "snippet": snip}

    # 1. Direct edge pass
    ok1, r1 = evaluate(edges=(180, 210), branches=[], pc_audit_nonempty=False)
    cases.append(("pcs_180_pass", ok1 and "PASS:" in r1, r1))

    # 2. Fallback branch >= 90% pass with PC audit
    b_92 = [br(1150 + i, 5, 1, 1) for i in range(11)] + [br(1199, 5, 1, 0, "if (over)")]  # 23/24 = 95.83%
    ok2, r2 = evaluate(edges=(138, 210), branches=b_92, pc_audit_nonempty=True)
    cases.append(("pcs_low_branch_90_pass", ok2 and "L1199:5" in r2 and "if (over)" in r2, r2))

    # 3. Fallback branch < 90% fail
    b_85 = [br(1150 + i, 5, 1, 1) for i in range(7)] + [br(1200 + i, 5, 1, 0) for i in range(3)]  # 17/20 = 85.0%
    ok3, r3 = evaluate(edges=(138, 210), branches=b_85, pc_audit_nonempty=True)
    cases.append(("pcs_low_branch_85_fail", not ok3 and "FAIL:" in r3, r3))

    # 4. Fallback branch >= 90% without PC audit fail
    ok4, r4 = evaluate(edges=(138, 210), branches=b_92, pc_audit_nonempty=False)
    cases.append(("pcs_low_branch_90_no_audit_fail", not ok4 and "PC audit" in r4, r4))

    # 5. Missing COVERED_FUNC fail
    ok5, r5 = evaluate(edges=None, branches=b_92, pc_audit_nonempty=True)
    cases.append(("missing_func_fail", not ok5 and "not found" in r5, r5))

    # 6. Log parser sanity
    parsed = parse_fuzz_log_edges("COVERED_FUNC: hits: 100 edges: 147/210 takx_rewrite_tags\n")
    cases.append(("parse_log_edges_ok", parsed == (147, 210), str(parsed)))

    # 7. Ignore lambda/nested overload lines matching takx_rewrite_tags::$_0
    lambda_log = (
        "COVERED_FUNC: hits: 3330 edges: 138/210 takx_rewrite_tags /src/takx_c.cpp:1127\n"
        "COVERED_FUNC: hits: 100 edges: 6/10 takx_rewrite_tags::$_0 /src/takx_c.cpp:1139\n"
    )
    parsed_l = parse_fuzz_log_edges(lambda_log)
    cases.append(("ignore_lambda_overload_match", parsed_l == (138, 210), str(parsed_l)))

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
    ap.add_argument("--fuzz-log", type=pathlib.Path)
    ap.add_argument("--cov-json", type=pathlib.Path)
    ap.add_argument("--cov-show", type=pathlib.Path)
    ap.add_argument("--src", type=pathlib.Path, default=pathlib.Path("src/takx/takx_c.cpp"))
    ap.add_argument("--pc-audit", type=pathlib.Path)
    ap.add_argument("--out", type=pathlib.Path)
    ap.add_argument("--min-edges", type=int, default=180)
    ap.add_argument("--min-branch-pct", type=float, default=90.0)
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    if not args.fuzz_log or not args.fuzz_log.is_file():
        print("ERROR: --fuzz-log is required and must exist", file=sys.stderr)
        return 2

    log_text = args.fuzz_log.read_text(encoding="utf-8", errors="replace")
    edges = parse_fuzz_log_edges(log_text)
    branches: list[dict] = []
    if args.cov_json and args.cov_json.is_file():
        export_doc = json.loads(args.cov_json.read_text(encoding="utf-8"))
        branches = parse_branches_from_export(export_doc, args.src)
    if not branches and args.cov_show and args.cov_show.is_file():
        s_line, e_line = find_func_span(args.src)
        branches = parse_branches_from_show(args.cov_show.read_text(encoding="utf-8", errors="replace"), args.src, s_line, e_line)

    audit_ok = bool(args.pc_audit and args.pc_audit.is_file() and args.pc_audit.stat().st_size > 0)
    ok, report = evaluate(
        edges=edges,
        branches=branches,
        pc_audit_nonempty=audit_ok,
        min_edges=args.min_edges,
        min_branch_pct=args.min_branch_pct,
    )
    print(report)
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(report + "\n", encoding="utf-8")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
