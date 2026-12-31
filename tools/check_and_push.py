#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Run cheap local checks (format, docs, self-tests, syntax-only compilers) and push HEAD.

Runs zero builds, benchmarks, or test suites on this laptop. Stops at the first failure.
"""

from __future__ import annotations

import argparse
import os
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
CF_VERSION = "23.1.5"
CF_DIRS = ("include", "src", "examples", "tools", "tests/unit", "tests/c_api")
CF_EXTS = {".hpp", ".cpp", ".h", ".c"}
CLANG_CL = pathlib.Path(r"C:\Program Files\LLVM\bin\clang-cl.exe")

DOC_SELF_TESTS: tuple[list[str], ...] = (
    ["tools/check_docs.py", "--self-test"],
    ["tools/ci_plan.py", "--self-test"],
    ["tools/check_suite_times.py", "--self-test"],
    ["tools/verify_release_notes.py", "--mode", "self-test"],
    ["tools/check_fuzz_encode_stats.py", "--self-test"],
    ["tools/check_tag_rewriter_fuzz_cov.py", "--self-test"],
    ["tools/bench_public.py", "--self-test"],
    ["tools/compare_corpus_bytes.py", "--self-test"],
    ["tools/compare_generated_bytes.py", "--self-test"],
    ["tools/build_wheel.py", "--self-test"],
    ["tools/bench_competitor_timing.py", "--self-test"],
    [
        "tools/bench_competitor_timing.py",
        "--check-agreement",
        "docs/assets/competitor_timing_win64_run1.json",
        "docs/assets/competitor_timing_win64_run2.json",
        "--max-diff-pct",
        "5.0",
    ],
    ["tools/bench_timing.py", "--self-test"],
)


def run_step(cmd: list[str], label: str) -> None:
    print(f"==> {label}", flush=True)
    proc = subprocess.run(cmd, cwd=str(ROOT))
    if proc.returncode != 0:
        raise SystemExit(proc.returncode)


def ensure_clang_format() -> pathlib.Path:
    venv_dir = pathlib.Path(
        os.environ.get("TAKX_CF_VENV", str(pathlib.Path.home() / ".cache" / f"takx-clang-format-{CF_VERSION}"))
    )
    if os.name == "nt":
        cf_bin = venv_dir / "Scripts" / "clang-format.exe"
        pip_bin = venv_dir / "Scripts" / "pip.exe"
    else:
        cf_bin = venv_dir / "bin" / "clang-format"
        pip_bin = venv_dir / "bin" / "pip"

    if cf_bin.is_file():
        out = subprocess.run([str(cf_bin), "--version"], capture_output=True, text=True)
        if out.returncode == 0 and CF_VERSION in out.stdout:
            return cf_bin

    venv_dir.parent.mkdir(parents=True, exist_ok=True)
    run_step([sys.executable, "-m", "venv", str(venv_dir)], f"Create clang-format {CF_VERSION} venv outside repo")
    run_step([str(pip_bin), "install", "--quiet", f"clang-format=={CF_VERSION}"], f"Install clang-format=={CF_VERSION}")
    return cf_bin


def collect_format_files() -> list[str]:
    files: list[str] = []
    for rel_dir in CF_DIRS:
        base = ROOT / rel_dir
        if not base.is_dir():
            continue
        for p in base.rglob("*"):
            if p.is_file() and p.suffix in CF_EXTS:
                files.append(p.relative_to(ROOT).as_posix())
    files.sort()
    return files


def current_branch() -> str:
    proc = subprocess.run(["git", "rev-parse", "--abbrev-ref", "HEAD"], cwd=str(ROOT), capture_output=True, text=True)
    if proc.returncode != 0:
        raise SystemExit(proc.returncode)
    return proc.stdout.strip()


def changed_cpp_files() -> list[str]:
    base_ref = "origin/main"
    mb = subprocess.run(["git", "merge-base", base_ref, "HEAD"], cwd=str(ROOT), capture_output=True, text=True)
    diff_base = mb.stdout.strip() if mb.returncode == 0 and mb.stdout.strip() else "HEAD~1"
    seen: set[str] = set()
    for args in (
        ["git", "diff", "--name-only", "--diff-filter=ACMR", f"{diff_base}...HEAD"],
        ["git", "diff", "--name-only", "--diff-filter=ACMR"],
        ["git", "diff", "--cached", "--name-only", "--diff-filter=ACMR"],
    ):
        proc = subprocess.run(args, cwd=str(ROOT), capture_output=True, text=True)
        if proc.returncode == 0:
            for ln in proc.stdout.splitlines():
                s = ln.strip().replace("\\", "/")
                if s.endswith(".cpp") and (ROOT / s).is_file():
                    seen.add(s)
    return sorted(seen)


def check_busy_compilers() -> None:
    if os.name != "nt":
        return
    proc = subprocess.run(
        [
            "powershell",
            "-NoProfile",
            "-Command",
            "Get-Process cl,clang-cl,dotnet,testhost,ninja -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Name",
        ],
        capture_output=True,
        text=True,
    )
    running = [ln.strip() for ln in proc.stdout.splitlines() if ln.strip()]
    if running:
        print(f"ERROR: another compiler/test process is already running: {', '.join(running)}", file=sys.stderr)
        raise SystemExit(1)


def main() -> int:
    ap = argparse.ArgumentParser(description="Check formatting, docs, self-tests, and syntax, then push HEAD.")
    ap.add_argument("--fix-format", action="store_true", help="Format C/C++ files in place before checking")
    ap.add_argument("--no-push", action="store_true", help="Run all checks without pushing")
    args = ap.parse_args()

    cf_bin = ensure_clang_format()
    cf_files = collect_format_files()
    if args.fix_format:
        run_step([str(cf_bin), "-i", *cf_files], f"Format {len(cf_files)} C/C++ files with clang-format {CF_VERSION}")
    run_step(
        [str(cf_bin), "--dry-run", "--Werror", *cf_files],
        f"Check formatting ({len(cf_files)} files, clang-format {CF_VERSION})",
    )

    branch = current_branch()
    doc_cmd = [sys.executable, "tools/check_docs.py"]
    if re.match(r"^release/v", branch):
        doc_cmd.append("--release-prep")
    run_step(doc_cmd, f"Check docs ({'release-prep' if '--release-prep' in doc_cmd else 'standard'})")

    for test_args in DOC_SELF_TESTS:
        run_step([sys.executable, *test_args], f"Self-test: {' '.join(test_args)}")

    cpps = changed_cpp_files()
    if cpps:
        check_busy_compilers()
        for cpp in cpps:
            run_step(
                [
                    "wsl",
                    "-d",
                    "Ubuntu",
                    "--",
                    "g++",
                    "-std=c++20",
                    "-fsyntax-only",
                    "-Wall",
                    "-Wextra",
                    "-Wpedantic",
                    "-Werror",
                    "-Iinclude",
                    "-Isrc/io",
                    "-Isrc/takx",
                    cpp,
                ],
                f"WSL g++ syntax check: {cpp}",
            )
            if os.name == "nt" and CLANG_CL.is_file():
                run_step(
                    [
                        str(CLANG_CL),
                        "/std:c++20",
                        "/EHsc",
                        "/W4",
                        "/WX",
                        "/Zs",
                        "/Iinclude",
                        "/Isrc/io",
                        "/Isrc/takx",
                        cpp.replace("/", "\\"),
                    ],
                    f"clang-cl syntax check: {cpp}",
                )

    if args.no_push:
        print("All local checks passed (--no-push).")
        return 0

    status = subprocess.run(["git", "status", "--porcelain"], cwd=str(ROOT), capture_output=True, text=True)
    if status.stdout.strip():
        print("ERROR: working tree has uncommitted changes; commit before pushing.", file=sys.stderr)
        return 1

    run_step(["git", "push", "-u", "origin", "HEAD"], f"Push branch {branch} to origin")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
