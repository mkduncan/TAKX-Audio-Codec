#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Aggregates and gates fuzz_takx_encode multi-frame and per-channel-count logs.

Used by `.github/workflows/fuzz.yml` across one or more `fuzz_takx_encode` shards.
Run `--self-test` to prove every failure condition exits non-zero.
"""

from __future__ import annotations

import argparse
import pathlib
import re
import sys
import tempfile

PRESETS = ("p0", "p1", "p2", "p3", "p4", "p4m")
DONE_RE = re.compile(r"#\d+\s+DONE\s+.*")
MF_RE = re.compile(r"FUZZ_TAKX_ENCODE_MULTIFRAME_SUMMARY\s+total_inputs=(\d+)(.*)")
CH_RE = re.compile(r"FUZZ_TAKX_ENCODE_CHANNELS_SUMMARY(.*)")
RSS_RE = re.compile(r"stat::peak_rss_mb:\s*(\d+)")
SLOW_RE = re.compile(r"stat::slowest_unit_time_sec:\s*(\d+)")


def check_logs(
    log_paths: list[pathlib.Path],
    crash_dirs: list[pathlib.Path],
    min_mf: int,
    min_stereo_mf: int,
    min_expected_logs: int = 1,
) -> tuple[list[str], str]:
    errors: list[str] = []
    for cd in crash_dirs:
        if cd.is_dir():
            bad = sorted(
                p.name
                for p in cd.rglob("*")
                if p.is_file() and any(k in p.name for k in ("crash-", "timeout-", "oom-", "leak-"))
            )
            if bad:
                errors.append(f"Crash/timeout/oom/leak artifacts present in {cd}: {bad}")

    if len(log_paths) < min_expected_logs:
        errors.append(f"Expected at least {min_expected_logs} worker log(s), found {len(log_paths)}")

    sum_mf = {p: 0 for p in PRESETS}
    sum_tot = {p: 0 for p in PRESETS}
    sum_ch = {p: [0] * 6 for p in PRESETS}
    grand_tot = 0
    max_rss = 0
    max_slow = 0
    lines_out: list[str] = []

    for lp in sorted(log_paths):
        if not lp.is_file():
            errors.append(f"Missing worker log: {lp}")
            continue
        text = lp.read_text(encoding="utf-8", errors="replace")
        done = DONE_RE.search(text)
        mf_m = MF_RE.search(text)
        ch_m = CH_RE.search(text)
        if not done:
            errors.append(f"{lp.name}: missing libFuzzer DONE line")
            continue
        if not mf_m:
            errors.append(f"{lp.name}: missing FUZZ_TAKX_ENCODE_MULTIFRAME_SUMMARY")
            continue
        if not ch_m:
            errors.append(f"{lp.name}: missing FUZZ_TAKX_ENCODE_CHANNELS_SUMMARY")
            continue

        rss_m = RSS_RE.findall(text)
        if rss_m:
            max_rss = max(max_rss, max(int(x) for x in rss_m))
        slow_m = SLOW_RE.findall(text)
        if slow_m:
            max_slow = max(max_slow, max(int(x) for x in slow_m))

        grand_tot += int(mf_m.group(1))
        loc_mf = {p: 0 for p in PRESETS}
        seen_mf: set[str] = set()
        for k, a, b in re.findall(r"\b(p[0-4]m?)=(\d+)/(\d+)", mf_m.group(2)):
            seen_mf.add(k)
            loc_mf[k] = int(a)
            sum_mf[k] += int(a)
            sum_tot[k] += int(b)
        if seen_mf != set(PRESETS):
            errors.append(f"{lp.name}: missing preset(s) in MULTIFRAME summary: {sorted(set(PRESETS) - seen_mf)}")
        seen_ch: set[str] = set()
        for k, csv_s in re.findall(r"\b(p[0-4]m?)=([0-9,]+)", ch_m.group(1)):
            seen_ch.add(k)
            vals = [int(x) for x in csv_s.split(",")]
            if len(vals) != 6:
                errors.append(f"{lp.name}: malformed channel counts for {k}: {csv_s}")
                continue
            if sum(vals) != loc_mf[k]:
                errors.append(f"{lp.name}: {k} channel sum {sum(vals)} != multiframe {loc_mf[k]}")
            for i in range(6):
                sum_ch[k][i] += vals[i]
        if seen_ch != set(PRESETS):
            errors.append(f"{lp.name}: missing preset(s) in CHANNELS summary: {sorted(set(PRESETS) - seen_ch)}")
        lines_out.append(f"[{lp.name}] {done.group(0).strip()}")
        lines_out.append(f"[{lp.name}] {mf_m.group(0).strip()}")
        lines_out.append(f"[{lp.name}] {ch_m.group(0).strip()}")

    mf_parts = " ".join(f"{p}={sum_mf[p]}/{sum_tot[p]}" for p in PRESETS)
    ch_parts = " ".join(f"{p}=" + ",".join(str(x) for x in sum_ch[p]) for p in PRESETS)
    st_parts = " ".join(f"{p}={sum(sum_ch[p][1:])}/{sum_mf[p]}" for p in PRESETS)
    lines_out.append(
        f"FUZZ_TAKX_ENCODE_MULTIFRAME_COMBINED workers={len(log_paths)} total_inputs={grand_tot} "
        f"max_rss_mb={max_rss} max_slowest_s={max_slow} {mf_parts}"
    )
    lines_out.append(f"FUZZ_TAKX_ENCODE_CHANNELS_COMBINED {ch_parts}")
    lines_out.append(f"FUZZ_TAKX_ENCODE_STEREO_COMBINED {st_parts}")

    bad_mf = [f"{p}={sum_mf[p]}<{min_mf}" for p in PRESETS if sum_mf[p] < min_mf]
    if bad_mf:
        errors.append(f"multi-frame floor ({min_mf}) not met: {', '.join(bad_mf)}")
    bad_st = [f"{p}={sum(sum_ch[p][1:])}<{min_stereo_mf}" for p in PRESETS if sum(sum_ch[p][1:]) < min_stereo_mf]
    if bad_st:
        errors.append(f"stereo/wide (>=2 ch) multi-frame floor ({min_stereo_mf}) not met: {', '.join(bad_st)}")

    if not errors:
        lines_out.append(
            f"PASS: all 6 presets reached >= {min_mf} multi-frame and >= {min_stereo_mf} stereo/wide (>=2 ch) multi-frame inputs."
        )
    return errors, "\n".join(lines_out)


def run_self_test() -> int:
    def make_log(mf=120, tot=150, ch="20,90,5,3,1,1", done=True, with_ch=True):
        s = ""
        if done:
            s += "#151 DONE cov: 1000 ft: 2000 corp: 10/1Kb rss: 400Mb\n"
        s += "stat::peak_rss_mb: 400\nstat::slowest_unit_time_sec: 12\n"
        s += "FUZZ_TAKX_ENCODE_MULTIFRAME_SUMMARY total_inputs=" + str(tot * 6) + " " + " ".join(
            f"{p}={mf}/{tot}" for p in PRESETS
        ) + "\n"
        if with_ch:
            s += "FUZZ_TAKX_ENCODE_CHANNELS_SUMMARY " + " ".join(f"{p}={ch}" for p in PRESETS) + "\n"
        return s

    cases = [
        ("valid_pass", make_log(), None, 100, 100, True),
        ("missing_done", make_log(done=False), None, 100, 100, False),
        ("missing_ch", make_log(with_ch=False), None, 100, 100, False),
        ("low_mf", make_log(mf=99, ch="0,99,0,0,0,0"), None, 100, 50, False),
        ("low_stereo", make_log(mf=120, ch="50,70,0,0,0,0"), None, 100, 100, False),
        ("ch_sum_mismatch", make_log(mf=120, ch="10,10,0,0,0,0"), None, 100, 10, False),
        ("crash_artifact", make_log(), "crash-deadbeef", 100, 100, False),
        ("timeout_artifact", make_log(), "p4m-timeout-1234", 100, 100, False),
        ("missing_preset", make_log().replace(" p4m=120/150", ""), None, 100, 100, False),
        ("too_few_logs", make_log(), None, 100, 100, False),
    ]
    for name, body, art, mmf, mst, expect_ok in cases:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            lp = root / "fuzz-w0.log"
            lp.write_text(body, encoding="utf-8")
            cd = root / "crashes"
            cd.mkdir()
            if art:
                (cd / art).write_bytes(b"x")
            min_logs = 2 if name == "too_few_logs" else 1
            errs, _ = check_logs([lp], [cd], mmf, mst, min_logs)
            if expect_ok and errs:
                raise AssertionError(f"{name}: expected PASS, got {errs}")
            if not expect_ok and not errs:
                raise AssertionError(f"{name}: expected FAIL, got PASS")
            print(f"  [PASS] {name} -> {'OK' if expect_ok else 'REJECTED: ' + errs[0]}")
    print(f"SUMMARY [check_fuzz_encode_stats_self_test]: PASS={len(cases)}, FAIL=0, TOTAL={len(cases)}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--log-dir", action="append", default=[], help="Directory to scan recursively for fuzz-*.log")
    ap.add_argument("--log-list", default="", help="Optional file listing expected log filenames (relative to cwd)")
    ap.add_argument("--crash-dir", action="append", default=[])
    ap.add_argument("--min-mf", type=int, default=0)
    ap.add_argument("--min-stereo-mf", type=int, default=0)
    ap.add_argument("--min-logs", type=int, default=1)
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    logs: list[pathlib.Path] = []
    if args.log_list:
        llp = pathlib.Path(args.log_list)
        if not llp.is_file():
            print(f"ERROR: missing expected log list: {llp}", file=sys.stderr)
            return 1
        logs.extend(pathlib.Path(ln.strip()) for ln in llp.read_text(encoding="utf-8").splitlines() if ln.strip())
    for d in args.log_dir:
        dp = pathlib.Path(d)
        if dp.is_dir():
            logs.extend(sorted(dp.rglob("fuzz-*.log")))

    errors, summary = check_logs(
        logs,
        [pathlib.Path(d) for d in args.crash_dir],
        args.min_mf,
        args.min_stereo_mf,
        args.min_logs,
    )
    print(summary)
    if errors:
        for e in errors:
            print(f"ERROR: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
