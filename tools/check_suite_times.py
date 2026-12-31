#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Fail when a folder suite needs more than a third of its time limit.

Reads the durations from ``ctest --output-junit`` and the limits from
``CMakeLists.txt``. A suite that takes three times as long as usual on one
system would otherwise pass until the day it reaches its limit.
"""

from __future__ import annotations

import argparse
import pathlib
import re
import sys
import xml.etree.ElementTree as ET

ROOT = pathlib.Path(__file__).resolve().parent.parent
LIMIT_RE = re.compile(r"set_tests_properties\(((?:folder_[a-z]+|foreign_tags)_suite) PROPERTIES[^)]*\bTIMEOUT (\d+)\)")
MAX_SHARE = 1.0 / 3.0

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
    errors = check(durations, limits)
    for err in errors:
        print(f"ERROR: {err}", file=sys.stderr)
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
