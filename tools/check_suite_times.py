#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Fail when a folder suite needs more than a third of its time limit.

Reads the durations from ``ctest --output-junit`` and the limits from
``CMakeLists.txt``. A suite that takes three times as long as usual on one
system would otherwise pass until the day it reaches its limit.

A suite over its share runs twice more, and its shortest time counts: the
Intel Macs of GitHub have slow minutes, in which every version is slow.
"""

from __future__ import annotations

import argparse
import pathlib
import re
import subprocess
import sys
import xml.etree.ElementTree as ET
from typing import Callable

ROOT = pathlib.Path(__file__).resolve().parent.parent
LIMIT_RE = re.compile(r"set_tests_properties\(((?:folder_[a-z]+|foreign_tags)_suite) PROPERTIES[^)]*\bTIMEOUT (\d+)\)")
MAX_SHARE = 1.0 / 3.0
RUNS_AGAIN = 2

# Build & Test run 52204522644, macOS ARM64: decoding passed with 1.15 s left of the 180 s it had then
RUN_52204522644_MACOS_ARM64 = {
    "folder_convert_suite": 70.35,
    "folder_decode_suite": 178.85,
    "folder_prune_suite": 17.70,
}
# The slowest usual durations: release run 52267274445 on the Intel Mac
RUN_52267274445_MACOS_INTEL = {
    "folder_convert_suite": 67.68,
    "folder_decode_suite": 107.87,
    "folder_prune_suite": 16.94,
    "folder_source_suite": 9.50,
}


def read_limits(cmake_text: str) -> dict[str, float]:
    return {name: float(limit) for name, limit in LIMIT_RE.findall(cmake_text)}


def read_durations(junit_text: str) -> dict[str, float]:
    return {
        str(case.get("name")): float(case.get("time", "nan"))
        for case in ET.fromstring(junit_text).iter("testcase")
        if case.get("status") == "run"
    }


def check(durations: dict[str, float], limits: dict[str, float]) -> list[str]:
    errors = [] if limits else ["CMakeLists.txt gives no folder suite a time limit"]
    for name, limit in sorted(limits.items()):
        if name not in durations:
            errors.append(f"{name} did not run")
        elif not durations[name] <= limit * MAX_SHARE:
            errors.append(
                f"{name} took {durations[name]:.1f} s, more than a third of its limit of {limit:.0f} s. "
                "Find out what became slower before you raise the limit."
            )
    return errors


def run_again(build: pathlib.Path, name: str) -> float | None:
    """The duration of one more run of the suite, or None when it fails."""
    out = build.resolve() / "suite_times_again.xml"
    out.unlink(missing_ok=True)
    cmd = ["ctest", "--test-dir", str(build), "-C", "Release", "-R", f"^{name}$", "--output-on-failure", "--output-junit", str(out)]
    if subprocess.run(cmd, check=False).returncode != 0 or not out.is_file():
        return None
    return read_durations(out.read_text(encoding="utf-8")).get(name)


def measure_slow_ones_again(durations: dict[str, float], limits: dict[str, float], again: Callable[[str], float | None]) -> list[str]:
    """Puts the shortest of all runs into `durations`. Returns the suites that failed when they ran again."""
    failed = []
    for name, limit in sorted(limits.items()):
        if name not in durations or durations[name] <= limit * MAX_SHARE:
            continue
        for _ in range(RUNS_AGAIN):
            seconds = again(name)
            if seconds is None:
                failed.append(f"{name} failed when it ran again")
                break
            print(f"{name}: {durations[name]:.1f} s, and {seconds:.1f} s when it ran again")
            durations[name] = min(durations[name], seconds)
    return failed


def self_test(limits: dict[str, float]) -> int:
    def junit(durations: dict[str, float], status: str = "run") -> str:
        cases = "".join(f'<testcase name="{n}" classname="{n}" time="{t}" status="{status}"/>' for n, t in durations.items())
        return f'<?xml version="1.0" encoding="UTF-8"?><testsuite name="x">{cases}</testsuite>'

    assert set(limits) == {*RUN_52267274445_MACOS_INTEL, "folder_record_suite", "folder_restore_suite", "folder_retag_suite", "folder_copy_suite", "foreign_tags_suite"}, f"limits found for {sorted(limits)}"
    limits = {name: limits[name] for name in RUN_52267274445_MACOS_INTEL}  # neither run had the newer suites
    slow = check(read_durations(junit(RUN_52204522644_MACOS_ARM64)), limits)
    assert len(slow) == 2 and slow[0].startswith("folder_decode_suite took 178.8"), slow
    assert slow[1] == "folder_source_suite did not run", slow
    assert check(read_durations(junit(RUN_52267274445_MACOS_INTEL)), limits) == []
    without = {n: t for n, t in RUN_52267274445_MACOS_INTEL.items() if n != "folder_prune_suite"}
    assert check(read_durations(junit(without)), limits) == ["folder_prune_suite did not run"]
    assert len(check(read_durations(junit(RUN_52267274445_MACOS_INTEL, "notrun")), limits)) == len(limits)
    assert len(check(RUN_52267274445_MACOS_INTEL, {})) == 1

    # Release run 52991401168, Intel Mac: 40.2 s in a slow minute, and a median of 21.0 s on the next machine
    def after_runs(first: float, later: list[float | None]) -> tuple[list[str], int]:
        durations = {**RUN_52267274445_MACOS_INTEL, "folder_source_suite": first}
        left = list(later)
        errors = measure_slow_ones_again(durations, limits, lambda _name: left.pop(0))
        return errors + check(durations, limits), len(later) - len(left)

    budget = limits["folder_source_suite"] * MAX_SHARE
    assert after_runs(budget, []) == ([], 0)
    assert after_runs(budget + 0.2, [21.0, 20.9]) == ([], 2)
    errors, runs = after_runs(budget + 0.2, [budget + 9.0, budget + 0.1])
    assert runs == 2 and len(errors) == 1 and errors[0].startswith(f"folder_source_suite took {budget + 0.1:.1f} s"), errors
    errors, runs = after_runs(budget + 0.2, [None, 1.0])
    assert runs == 1 and errors[0] == "folder_source_suite failed when it ran again", errors
    print("check_suite_times.py self-test: PASS")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("junit", nargs="?", type=pathlib.Path, help="file written by ctest --output-junit")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    limits = read_limits((ROOT / "CMakeLists.txt").read_text(encoding="utf-8"))
    if args.self_test:
        return self_test(limits)
    if args.junit is None:
        ap.error("name the file written by ctest --output-junit")
    durations = read_durations(args.junit.read_text(encoding="utf-8"))
    for name, limit in sorted(limits.items()):
        print(f"{name}: {durations.get(name, float('nan')):.1f} s of {limit:.0f} s")
    errors = measure_slow_ones_again(durations, limits, lambda name: run_again(args.junit.parent, name))
    errors += check(durations, limits)
    for err in errors:
        print(f"ERROR: {err}", file=sys.stderr)
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
