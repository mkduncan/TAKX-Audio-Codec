#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Cross-platform full verification runner for TAKX Audio Codec.

Works identically on Windows (PowerShell/cmd), Linux, and macOS using only the
Python 3 standard library. Runs every suite inside an isolated temporary
working directory so generated test files never pollute the repository.

Usage:
    python tests/run_all.py
    python tests/run_all.py --takc build/bin/Release/takc.exe
    python tests/run_all.py --ref-takc Reference/Applications/Takc.exe
    python tests/run_all.py --quick
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SUMMARY_RE = re.compile(r"^SUMMARY \[[^\]]+\]:\s*(.+)$", re.MULTILINE)
PASS_RE = re.compile(r"\bPASS=(\d+)")
FAIL_RE = re.compile(r"\bFAIL=(\d+)")
TOTAL_RE = re.compile(r"\bTOTAL=(\d+)")


def resolve_takc(explicit: str | None) -> Path:
    candidates: list[Path] = []
    if explicit:
        candidates.append(Path(explicit))
    env_bin = os.environ.get("TAKC_BIN")
    if env_bin:
        candidates.append(Path(env_bin))
    for rel in (
        "build/bin/takc.exe",
        "build/bin/Release/takc.exe",
        "build/bin/takc",
        "takc.exe",
        "takc",
    ):
        candidates.append(ROOT / rel)
    for p in candidates:
        if p.is_file():
            return p.resolve()
    raise FileNotFoundError(
        "Could not locate built takc binary (pass --takc or set TAKC_BIN after building with CMake)."
    )


def resolve_ref_takc(explicit: str | None) -> Path | None:
    for cand in (
        explicit,
        os.environ.get("TAKC_EXE"),
        str(ROOT / "Reference" / "Applications" / "Takc.exe"),
    ):
        if cand and Path(cand).is_file():
            p = Path(cand).resolve()
            if os.name != "nt" and p.suffix.lower() == ".exe" and shutil.which("wine") is None:
                continue
            return p
    return None


def find_posix_sh() -> str | None:
    if os.name != "nt":
        return shutil.which("sh")
    for cand in (
        r"C:\Program Files\Git\bin\sh.exe",
        r"C:\Program Files\Git\usr\bin\sh.exe",
    ):
        if Path(cand).is_file():
            return cand
    return shutil.which("sh")


def parse_summary(output: str) -> tuple[str, int | None, int | None, int | None]:
    matches = SUMMARY_RE.findall(output)
    if not matches:
        return "", None, None, None
    line = matches[-1].strip()
    pm = PASS_RE.search(line)
    fm = FAIL_RE.search(line)
    tm = TOTAL_RE.search(line)
    return (
        line,
        int(pm.group(1)) if pm else None,
        int(fm.group(1)) if fm else None,
        int(tm.group(1)) if tm else None,
    )


def run_suite(
    name: str,
    cmd: list[str],
    cwd: Path,
    env: dict[str, str],
    log_dir: Path,
) -> tuple[bool, str, int | None, int | None, int | None]:
    print(f"== {name}", flush=True)
    proc = subprocess.run(cmd, cwd=str(cwd), env=env, capture_output=True, text=True)
    combined = proc.stdout + ("\n" + proc.stderr if proc.stderr else "")
    log_path = log_dir / f"{name}.log"
    log_path.write_text(combined, encoding="utf-8", errors="replace")
    summary_text, p_cnt, f_cnt, t_cnt = parse_summary(combined)
    ok = proc.returncode == 0
    if ok:
        suffix = f"  ({summary_text})" if summary_text else ""
        print(f"PASS  {name}{suffix}", flush=True)
    else:
        print(f"FAIL  {name}  (exit {proc.returncode}, log: {log_path})", flush=True)
        for line in combined.splitlines()[-20:]:
            print(f"      {line}", flush=True)
    return ok, summary_text, p_cnt, f_cnt, t_cnt


def main() -> int:
    parser = argparse.ArgumentParser(description="Run TAKX Audio Codec verification suites.")
    parser.add_argument("--takc", help="Path to built takc binary (or set TAKC_BIN).")
    parser.add_argument("--ref-takc", help="Path to reference Takc.exe (or set TAKC_EXE).")
    parser.add_argument(
        "--san-takc",
        help="Optional ASan+UBSan takc binary; if supplied, also runs test_sanitizers.py.",
    )
    parser.add_argument(
        "--quick",
        action="store_true",
        help="Skip long 270/810-case matrix suites (test_roundtrip, test_decoder_matrix, test_encoder_matrix).",
    )
    parser.add_argument(
        "--keep-logs",
        action="store_true",
        help="Keep temporary directory and per-suite logs even when all suites pass.",
    )
    args = parser.parse_args()

    takc = resolve_takc(args.takc)
    ref_takc = resolve_ref_takc(args.ref_takc)
    has_ffmpeg = shutil.which("ffmpeg") is not None
    py = sys.executable

    print(f"takc binary : {takc}")
    print(f"ref Takc.exe: {ref_takc if ref_takc else 'not found (reference suites skipped)'}")
    print(f"ffmpeg      : {'found' if has_ffmpeg else 'not found (ffmpeg/matrix WAV generation skipped)'}")
    print(f"python      : {py}\n")

    tmp_dir = Path(tempfile.mkdtemp(prefix="takx_tests_"))
    log_dir = tmp_dir / "logs"
    run_dir = tmp_dir / "run"
    log_dir.mkdir(parents=True, exist_ok=True)
    run_dir.mkdir(parents=True, exist_ok=True)

    base_env = os.environ.copy()
    base_env["TAKC_BIN"] = str(takc)
    if ref_takc:
        base_env["TAKC_EXE"] = str(ref_takc)
    else:
        base_env.pop("TAKC_EXE", None)

    results: list[tuple[str, str, str]] = []
    failed_suites = 0
    grand_pass = 0
    grand_fail = 0
    grand_total = 0

    def record(name: str, ok: bool, summary: str, p: int | None, f: int | None, t: int | None) -> None:
        nonlocal failed_suites, grand_pass, grand_fail, grand_total
        if not ok:
            failed_suites += 1
        if p is not None and f is not None and t is not None:
            grand_pass += p
            grand_fail += f
            grand_total += t
        results.append((name, "PASS" if ok else "FAIL", summary or ("ok" if ok else "failed")))

    # 0. C++20 unit test binary (when built alongside takc)
    unit_bin = takc.parent / ("takx_unit_tests.exe" if takc.suffix.lower() == ".exe" else "takx_unit_tests")
    if unit_bin.is_file():
        record("cpp_unit_tests", *run_suite("cpp_unit_tests", [str(unit_bin)], ROOT, base_env, log_dir))

    # 1. Core Python suites (each uses its own temporary directory)
    for name, script in (
        ("test_conformance", ROOT / "tests" / "test_conformance.py"),
        ("test_takx", ROOT / "tests" / "test_takx.py"),
        ("test_multiformat", ROOT / "tests" / "test_multiformat.py"),
        ("test_decorrelation_fixtures", ROOT / "tests" / "test_decorrelation_fixtures.py"),
    ):
        record(name, *run_suite(name, [py, str(script)], ROOT, base_env, log_dir))

    # 2. Loud-stereo suite (writes into CWD/test_matrix/loud -> run in isolated run_dir)
    record(
        "test_loud_stereo",
        *run_suite(
            "test_loud_stereo",
            [py, str(ROOT / "tests" / "test_loud_stereo.py")],
            run_dir,
            base_env,
            log_dir,
        ),
    )

    # 3. Reference takdecomp_matrix.sh (when both reference Takc.exe and POSIX sh are available)
    if ref_takc:
        sh_bin = find_posix_sh()
        if sh_bin:
            sh_env = base_env.copy()
            sh_env["PYTHON"] = "python" if os.name == "nt" else py
            record(
                "takdecomp_matrix",
                *run_suite(
                    "takdecomp_matrix",
                    [sh_bin, str(ROOT / "tests" / "takdecomp_matrix.sh")],
                    ROOT,
                    sh_env,
                    log_dir,
                ),
            )
        else:
            print("SKIP  takdecomp_matrix (POSIX sh not found)")
            results.append(("takdecomp_matrix", "SKIP", "POSIX sh not found"))

    # 4. Generated WAV matrix + roundtrip / decoder_matrix / encoder_matrix
    if not args.quick:
        if has_ffmpeg:
            wav_ok, wav_sum, wp, wf, wt = run_suite(
                "generate_test_wavs",
                [py, str(ROOT / "tests" / "generate_test_wavs.py")],
                run_dir,
                base_env,
                log_dir,
            )
            record("generate_test_wavs", wav_ok, wav_sum, wp, wf, wt)
            if wav_ok:
                record(
                    "test_roundtrip",
                    *run_suite(
                        "test_roundtrip",
                        [py, str(ROOT / "tests" / "test_roundtrip.py")],
                        run_dir,
                        base_env,
                        log_dir,
                    ),
                )
                if ref_takc:
                    for mname in ("test_decoder_matrix", "test_encoder_matrix"):
                        record(
                            mname,
                            *run_suite(
                                mname,
                                [py, str(ROOT / "tests" / f"{mname}.py")],
                                run_dir,
                                base_env,
                                log_dir,
                            ),
                        )
        else:
            print("SKIP  generate_test_wavs / test_roundtrip / reference matrices (ffmpeg not found)")
            results.append(("test_roundtrip", "SKIP", "ffmpeg not found"))

    # 5. Optional ASan + UBSan sanitizer suite
    if args.san_takc:
        san_path = Path(args.san_takc).resolve()
        record(
            "test_sanitizers",
            *run_suite(
                "test_sanitizers",
                [py, str(ROOT / "tests" / "test_sanitizers.py"), str(san_path)],
                ROOT,
                base_env,
                log_dir,
            ),
        )

    print("\n=== Verification Summary ===")
    for name, status, detail in results:
        print(f"  {status:<4}  {name:<28}  {detail}")
    print(f"\nSuites failed : {failed_suites}")
    print(f"Checks counted: PASS={grand_pass}, FAIL={grand_fail}, TOTAL={grand_total}")

    if failed_suites == 0 and not args.keep_logs:
        shutil.rmtree(tmp_dir, ignore_errors=True)
    else:
        print(f"Logs retained : {log_dir}")
    return 0 if failed_suites == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
