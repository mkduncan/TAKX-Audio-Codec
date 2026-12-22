#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Check takx_rewrite_tags libFuzzer sanitizer PCs and corpus-replay llvm-cov branch coverage."""

from __future__ import annotations

import argparse
import collections
import json
import pathlib
import re
import subprocess
import sys

FUNC_NAME = "takx_rewrite_tags"
COVERED_FUNC_RE = re.compile(
    r"COVERED_FUNC:\s*hits:\s*\d+\s+edges:\s*(\d+)/(\d+)\s+" + FUNC_NAME + r"(?:\s|$)"
)
HEX_PC_RE = re.compile(r"0x[0-9a-fA-F]+")
SYMBOLIZED_LOC_RE = re.compile(r"UNCOVERED_PC:\s+(.+?):(\d+)(?::\d+)?\s*$")
SHOW_BRANCH_RE = re.compile(r"Branch\s+\((\d+):(\d+)\):\s*\[True:\s*(\d+),\s*False:\s*(\d+)\]")
SHOW_LINE_RE = re.compile(r"^\s*(\d+)\|")


def parse_fuzz_log_edges(log_text: str) -> tuple[int, int] | None:
    """Return (covered_edges, total_edges) for takx_rewrite_tags from libFuzzer -print_coverage=1 output."""
    match = None
    for m in COVERED_FUNC_RE.finditer(log_text):
        match = (int(m.group(1)), int(m.group(2)))
    return match


def extract_uncovered_pc_lines(log_text: str) -> tuple[str | None, list[str]]:
    """Return (header_line, uncovered_pc_lines) belonging strictly to takx_rewrite_tags."""
    header: str | None = None
    uncovered: list[str] = []
    in_func = False
    for ln in log_text.splitlines():
        if "COVERED_FUNC:" in ln:
            in_func = bool(COVERED_FUNC_RE.search(ln))
            if in_func:
                header = ln
                uncovered = []
        elif "UNCOVERED_FUNC:" in ln:
            in_func = False
        elif in_func and "UNCOVERED_PC:" in ln:
            uncovered.append(ln)
    return header, uncovered


def _is_unresolved_path(fpath: str) -> bool:
    s = fpath.strip()
    return not s or s in ("?", "??", "<invalid>") or s.startswith("??")


def _default_symbolize(fuzz_bin: pathlib.Path, pcs: list[str]) -> tuple[int, str, str]:
    proc = subprocess.run(
        ["llvm-symbolizer", f"--obj={fuzz_bin}", "--no-inlines"],
        input="\n".join(pcs) + "\n",
        text=True,
        capture_output=True,
        check=False,
    )
    return proc.returncode, proc.stdout, proc.stderr


def audit_uncovered_pcs(
    log_text: str,
    src_path: pathlib.Path,
    *,
    fuzz_bin: pathlib.Path | None = None,
    symbolize_fn=None,
) -> tuple[bool, str, str]:
    """Validate and summarize every UNCOVERED_PC inside takx_rewrite_tags.

    Supports both already-symbolized `UNCOVERED_PC: /path/file.cpp:line` entries emitted by libFuzzer
    and hex `UNCOVERED_PC: 0x...` addresses (resolved with `llvm-symbolizer --no-inlines` and exit-code check).
    Returns (ok, audit_report_text, error_message).
    """
    edges = parse_fuzz_log_edges(log_text)
    if edges is None:
        return False, "", f"'{FUNC_NAME}' COVERED_FUNC line not found in libFuzzer log"
    cov_e, tot_e = edges
    missing_edges = max(0, tot_e - cov_e)
    header, raw_lines = extract_uncovered_pc_lines(log_text)
    src_lines = src_path.read_text(encoding="utf-8", errors="replace").splitlines() if src_path.is_file() else []
    src_name = src_path.name

    out: list[str] = [header or f"COVERED_FUNC: edges: {cov_e}/{tot_e} {FUNC_NAME}"]
    if missing_edges == 0 and not raw_lines:
        out.append("All takx_rewrite_tags edges covered; 0 UNCOVERED_PC entries logged.")
        return True, "\n".join(out) + "\n", ""
    if missing_edges > 0 and not raw_lines:
        return False, "", f"expected {missing_edges} UNCOVERED_PC entries for {cov_e}/{tot_e} edges, found 0"

    resolved: list[tuple[str, int]] = []
    hex_pcs: list[str] = []
    for ln in raw_lines:
        out.append(ln)
        ms = SYMBOLIZED_LOC_RE.search(ln)
        if ms:
            fpath, lineno = ms.group(1), int(ms.group(2))
            if _is_unresolved_path(fpath):
                return False, "", f"unresolved UNCOVERED_PC location: {ln.strip()}"
            resolved.append((fpath, lineno))
            continue
        mh = HEX_PC_RE.search(ln)
        if mh:
            hex_pcs.append(mh.group(0))
            continue
        return False, "", f"unrecognized UNCOVERED_PC line format: {ln.strip()}"

    if hex_pcs:
        if fuzz_bin is None and symbolize_fn is None:
            return False, "", f"found {len(hex_pcs)} hex UNCOVERED_PC entries but no --fuzz-bin provided for symbolization"
        sym = symbolize_fn or _default_symbolize
        rc, sym_out, sym_err = sym(fuzz_bin, hex_pcs)
        if rc != 0:
            detail = (sym_err or sym_out).strip().splitlines()[0] if (sym_err or sym_out).strip() else "no output"
            return False, "", f"llvm-symbolizer failed (exit {rc}): {detail}"
        out.append("\n--- llvm-symbolizer output ---")
        out.append(sym_out.strip())
        # Parse llvm-symbolizer output (one location line per address block: <file>:<line>:<col>).
        sym_resolved: list[tuple[str, int]] = []
        for block in [b.strip() for b in sym_out.strip().split("\n\n") if b.strip()]:
            blines = [x.strip() for x in block.splitlines() if x.strip()]
            fn_ln = blines[0] if len(blines) >= 2 else ""
            loc_ln = blines[-1]
            ml = re.match(r"^(.+?):(\d+)(?::\d+)?$", loc_ln)
            if not ml:
                return False, "", f"could not parse llvm-symbolizer location line: {loc_ln}"
            fpath, lineno = ml.group(1), int(ml.group(2))
            if fn_ln == "??" or _is_unresolved_path(fpath):
                return False, "", f"unresolved llvm-symbolizer location: {fn_ln or '<none>'} at {loc_ln}"
            sym_resolved.append((fpath, lineno))
        if len(sym_resolved) != len(hex_pcs):
            return (
                False,
                "",
                f"llvm-symbolizer returned {len(sym_resolved)} location(s) for {len(hex_pcs)} hex PC(s)",
            )
        resolved.extend(sym_resolved)

    if resolved and not any(lineno > 0 for _fp, lineno in resolved):
        return False, "", "all uncovered edge locations have line 0 (missing debug line info)"

    if missing_edges > 0 and len(resolved) != missing_edges:
        return (
            False,
            "",
            f"resolved {len(resolved)} uncovered edge location(s), expected {missing_edges} ({cov_e}/{tot_e})",
        )

    counts = collections.Counter(resolved)
    out.append(f"\n--- Uncovered edge summary ({len(resolved)} edge(s) across {len(counts)} location(s)) ---")
    for (fpath, lineno), cnt in sorted(counts.items(), key=lambda kv: (kv[0][0], kv[0][1])):
        short = f"{pathlib.PurePosixPath(fpath).name}:{lineno}"
        snippet = ""
        if pathlib.PurePosixPath(fpath).name == src_name and 1 <= lineno <= len(src_lines):
            snippet = f" | {src_lines[lineno - 1].strip()}"
        out.append(f"  {cnt}x {short}{snippet}")

    return True, "\n".join(out) + "\n", ""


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
    pc_audit_ok: bool,
    pc_audit_error: str = "",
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
    if total_b > 0 and pct >= min_branch_pct and pc_audit_ok:
        lines.append(
            f"PASS (fallback): sanitizer edges {cov_e}/{tot_e} < {min_edges} with validated edge audit, "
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
    if not pc_audit_ok:
        reasons.append(f"PC audit failed: {pc_audit_error or 'missing or invalid edge audit'}")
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
    ok1, r1 = evaluate(edges=(180, 210), branches=[], pc_audit_ok=False)
    cases.append(("pcs_180_pass", ok1 and "PASS:" in r1, r1))

    # 2. Fallback branch >= 90% pass with validated audit
    b_92 = [br(1150 + i, 5, 1, 1) for i in range(11)] + [br(1199, 5, 1, 0, "if (over)")]  # 23/24 = 95.83%
    ok2, r2 = evaluate(edges=(138, 210), branches=b_92, pc_audit_ok=True)
    cases.append(("pcs_low_branch_90_pass", ok2 and "L1199:5" in r2 and "if (over)" in r2, r2))

    # 3. Fallback branch < 90% fail
    b_85 = [br(1150 + i, 5, 1, 1) for i in range(7)] + [br(1200 + i, 5, 1, 0) for i in range(3)]  # 17/20 = 85.0%
    ok3, r3 = evaluate(edges=(138, 210), branches=b_85, pc_audit_ok=True)
    cases.append(("pcs_low_branch_85_fail", not ok3 and "FAIL:" in r3, r3))

    # 4. Fallback branch >= 90% without PC audit fail
    ok4, r4 = evaluate(edges=(138, 210), branches=b_92, pc_audit_ok=False, pc_audit_error="found 0")
    cases.append(("pcs_low_branch_90_no_audit_fail", not ok4 and "PC audit" in r4, r4))

    # 5. Missing COVERED_FUNC fail
    ok5, r5 = evaluate(edges=None, branches=b_92, pc_audit_ok=True)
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

    # 8. Symbolized UNCOVERED_PC audit matches exact missing edge count
    sym_log = (
        "COVERED_FUNC: hits: 50 edges: 18/20 takx_rewrite_tags /repo/src/takx/takx_c.cpp:1127\n"
        "  UNCOVERED_PC: /repo/src/takx/takx_c.cpp:1145\n"
        "  UNCOVERED_PC: /repo/src/takx/takx_c.cpp:1145\n"
        "COVERED_FUNC: hits: 10 edges: 5/6 other_func /repo/src/takx/takx_c.cpp:10\n"
        "  UNCOVERED_PC: /repo/src/takx/takx_c.cpp:12\n"
    )
    ok8, txt8, err8 = audit_uncovered_pcs(sym_log, pathlib.Path("src/takx/takx_c.cpp"))
    cases.append(("symbolized_audit_ok", ok8 and "2x takx_c.cpp:1145" in txt8 and "2 edge(s)" in txt8, err8 or txt8))

    # 9. Hex UNCOVERED_PC audit with valid mocked symbolizer
    hex_log = (
        "COVERED_FUNC: hits: 50 edges: 18/20 takx_rewrite_tags\n"
        "  UNCOVERED_PC: 0x1000\n"
        "  UNCOVERED_PC: 0x1004\n"
    )
    ok9, txt9, err9 = audit_uncovered_pcs(
        hex_log,
        pathlib.Path("src/takx/takx_c.cpp"),
        symbolize_fn=lambda _b, _p: (0, "takx_rewrite_tags\n/repo/src/takx/takx_c.cpp:1145:17\n\ntakx_rewrite_tags\n/repo/src/takx/takx_c.cpp:1199:25\n", ""),
    )
    cases.append(("hex_audit_symbolized_ok", ok9 and "1x takx_c.cpp:1145" in txt9 and "1x takx_c.cpp:1199" in txt9, err9 or txt9))

    # 10. Hex UNCOVERED_PC audit rejects nonzero symbolizer exit code
    ok10, _txt10, err10 = audit_uncovered_pcs(
        hex_log,
        pathlib.Path("src/takx/takx_c.cpp"),
        symbolize_fn=lambda _b, _p: (1, "", "Unknown command line argument '--inlines=false'"),
    )
    cases.append(("hex_audit_symbolizer_error_rejected", not ok10 and "exit 1" in err10, err10))

    # 11. Missing UNCOVERED_PC lines when edges < total fails audit
    miss_log = "COVERED_FUNC: hits: 50 edges: 18/20 takx_rewrite_tags\n"
    ok11, _txt11, err11 = audit_uncovered_pcs(miss_log, pathlib.Path("src/takx/takx_c.cpp"))
    cases.append(("missing_uncovered_pcs_rejected", not ok11 and "found 0" in err11, err11))

    # 12. Hex UNCOVERED_PC audit rejects unresolved ??/??:0:0 symbolizer output
    ok12, _txt12, err12 = audit_uncovered_pcs(
        hex_log,
        pathlib.Path("src/takx/takx_c.cpp"),
        symbolize_fn=lambda _b, _p: (0, "??\n??:0:0\n\n??\n??:0:0\n", ""),
    )
    cases.append(("hex_audit_unresolved_rejected", not ok12 and "unresolved" in err12, err12))

    # 13. Symbolized UNCOVERED_PC audit rejects ??:0
    sym_unk_log = (
        "COVERED_FUNC: hits: 50 edges: 19/20 takx_rewrite_tags\n"
        "  UNCOVERED_PC: ??:0\n"
    )
    ok13, _txt13, err13 = audit_uncovered_pcs(sym_unk_log, pathlib.Path("src/takx/takx_c.cpp"))
    cases.append(("symbolized_audit_unresolved_rejected", not ok13 and "unresolved" in err13, err13))

    # 14. All-line-0 entries rejected while mixed positive + EH :0 entries pass
    all_zero_log = (
        "COVERED_FUNC: hits: 50 edges: 18/20 takx_rewrite_tags\n"
        "  UNCOVERED_PC: /repo/src/takx/takx_c.cpp:0\n"
        "  UNCOVERED_PC: /repo/src/takx/takx_c.cpp:0\n"
    )
    mixed_zero_log = (
        "COVERED_FUNC: hits: 50 edges: 18/20 takx_rewrite_tags\n"
        "  UNCOVERED_PC: /repo/src/takx/takx_c.cpp:1145\n"
        "  UNCOVERED_PC: /usr/include/c++/14/bits/stl_tree.h:0\n"
    )
    ok14a, _txt14a, err14a = audit_uncovered_pcs(all_zero_log, pathlib.Path("src/takx/takx_c.cpp"))
    ok14b, _txt14b, err14b = audit_uncovered_pcs(mixed_zero_log, pathlib.Path("src/takx/takx_c.cpp"))
    cases.append(
        (
            "line_zero_only_rejected_mixed_allowed",
            (not ok14a and "line 0" in err14a) and ok14b,
            f"all_zero=({ok14a},{err14a}) mixed=({ok14b},{err14b})",
        )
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
    ap.add_argument("--fuzz-log", type=pathlib.Path)
    ap.add_argument("--fuzz-bin", type=pathlib.Path, help="Fuzz executable for symbolizing hex UNCOVERED_PC entries")
    ap.add_argument("--cov-json", type=pathlib.Path)
    ap.add_argument("--cov-show", type=pathlib.Path)
    ap.add_argument("--src", type=pathlib.Path, default=pathlib.Path("src/takx/takx_c.cpp"))
    ap.add_argument("--pc-audit", type=pathlib.Path, help="Output path for validated uncovered-edge audit text")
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
    audit_ok, audit_text, audit_err = audit_uncovered_pcs(log_text, args.src, fuzz_bin=args.fuzz_bin)
    if args.pc_audit and audit_text:
        args.pc_audit.parent.mkdir(parents=True, exist_ok=True)
        args.pc_audit.write_text(audit_text, encoding="utf-8")

    branches: list[dict] = []
    if args.cov_json and args.cov_json.is_file():
        export_doc = json.loads(args.cov_json.read_text(encoding="utf-8"))
        branches = parse_branches_from_export(export_doc, args.src)
    if not branches and args.cov_show and args.cov_show.is_file():
        s_line, e_line = find_func_span(args.src)
        branches = parse_branches_from_show(args.cov_show.read_text(encoding="utf-8", errors="replace"), args.src, s_line, e_line)

    ok, report = evaluate(
        edges=edges,
        branches=branches,
        pc_audit_ok=audit_ok,
        pc_audit_error=audit_err,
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
