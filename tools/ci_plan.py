#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""CI budget planner and same-tree full-run detector.

Decides whether a workflow run should execute in ``full``, ``draft``,
``docs_only``, or ``skip_same_tree`` mode, and emits dynamic matrices for
``.github/workflows/ci.yml`` so branch-protected matrix check names always
report on ready docs-only pull requests without allocating macOS or Windows
runners.

Used by ``ci.yml``, ``matrix_compat.yml``, ``codeql.yml``, ``bench.yml``, and
imported by ``tools/verify_release_notes.py`` for strict full-run validation.
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import subprocess
import sys
from typing import Any, Callable

ROOT = pathlib.Path(__file__).resolve().parent.parent

CI_BUILD_MATRIX: tuple[dict[str, Any], ...] = (
    {
        "name": "Linux x64 (GCC)",
        "os": "ubuntu-24.04",
        "cc": "gcc",
        "cxx": "g++",
        "cmake_args": "-DTAKX_BUILD_SHARED=ON",
        "apt_packages": "cmake g++ ffmpeg python3-venv flac python3-mutagen",
        "takc_bin": "build/bin/takc",
        "run_tests": True,
        "run_scalar_check": True,
        "run_arm64_decode_bench": False,
        "run_python_runner": False,
        "build_wheel": True,
        "wheel_lib": "build/lib/libtakx.so.1",
        "wheel_tag": "linux_x86_64",
        "ctest_args": "-V",
        "asset": "takx-linux-x64-gcc",
    },
    {
        "name": "Linux x64 (Clang)",
        "os": "ubuntu-24.04",
        "cc": "clang",
        "cxx": "clang++",
        "cmake_args": "",
        "apt_packages": "cmake clang ffmpeg",
        "takc_bin": "build/bin/takc",
        "run_tests": True,
        "run_scalar_check": False,
        "run_arm64_decode_bench": False,
        "run_python_runner": False,
        "build_wheel": False,
        "wheel_lib": "",
        "wheel_tag": "",
        "ctest_args": "",
        "asset": "takx-linux-x64-clang",
    },
    {
        "name": "Linux ARM64 (GCC)",
        "os": "ubuntu-24.04-arm",
        "cc": "gcc",
        "cxx": "g++",
        "cmake_args": "-DTAKX_BUILD_SHARED=ON",
        "apt_packages": "cmake g++ ffmpeg python3-venv flac python3-mutagen",
        "takc_bin": "build/bin/takc",
        "run_tests": True,
        "run_scalar_check": True,
        "run_arm64_decode_bench": True,
        "run_python_runner": False,
        "build_wheel": True,
        "wheel_lib": "build/lib/libtakx.so.1",
        "wheel_tag": "linux_aarch64",
        "ctest_args": "",
        "asset": "takx-linux-arm64",
    },
    {
        "name": "Linux x86 32-bit (GCC)",
        "os": "ubuntu-24.04",
        "cc": "gcc",
        "cxx": "g++",
        "cmake_args": "-DCMAKE_C_FLAGS=-m32 -DCMAKE_CXX_FLAGS=-m32",
        "apt_packages": "cmake gcc g++ gcc-multilib g++-multilib ffmpeg",
        "takc_bin": "build/bin/takc",
        "run_tests": True,
        "run_scalar_check": False,
        "run_arm64_decode_bench": False,
        "run_python_runner": False,
        "build_wheel": False,
        "wheel_lib": "",
        "wheel_tag": "",
        "ctest_args": "",
        "asset": "takx-linux-x86",
    },
    {
        "name": "macOS ARM64",
        "os": "macos-15",
        "cc": "",
        "cxx": "",
        "cmake_args": "-DTAKX_BUILD_SHARED=ON",
        "apt_packages": "",
        "takc_bin": "build/bin/takc",
        "run_tests": True,
        "run_scalar_check": True,
        "run_arm64_decode_bench": False,
        "run_python_runner": False,
        "build_wheel": True,
        "wheel_lib": "build/lib/libtakx.1.dylib",
        "wheel_tag": "auto",
        "ctest_args": "",
        "asset": "takx-macos-arm64",
    },
    {
        "name": "Windows x64 (MSVC)",
        "os": "windows-2022",
        "cc": "",
        "cxx": "",
        "cmake_args": "-A x64 -DTAKX_BUILD_SHARED=ON",
        "apt_packages": "",
        "takc_bin": "build/bin/Release/takc.exe",
        "run_tests": True,
        "run_scalar_check": False,
        "run_arm64_decode_bench": False,
        "run_python_runner": True,
        "build_wheel": True,
        "wheel_lib": "build/bin/Release/takx.dll",
        "wheel_tag": "win_amd64",
        "ctest_args": "",
        "asset": "takx-windows-x64",
    },
    {
        "name": "Windows x86 (MSVC)",
        "os": "windows-2022",
        "cc": "",
        "cxx": "",
        "cmake_args": "-A Win32",
        "apt_packages": "",
        "takc_bin": "build/bin/Release/takc.exe",
        "run_tests": True,
        "run_scalar_check": False,
        "run_arm64_decode_bench": False,
        "run_python_runner": False,
        "build_wheel": False,
        "wheel_lib": "",
        "wheel_tag": "",
        "ctest_args": "",
        "asset": "takx-windows-x86",
    },
)

CI_DRAFT_BUILD_NAMES = frozenset({"Linux x64 (GCC)", "Windows x64 (MSVC)"})

CI_CONSUMER_MATRIX: tuple[dict[str, Any], ...] = (
    {"name": "Linux x64", "os": "ubuntu-24.04", "install_prefix": "/tmp/takx_install"},
    {"name": "macOS ARM64", "os": "macos-15", "install_prefix": "/tmp/takx_install"},
    {"name": "Windows x64", "os": "windows-2022", "install_prefix": "C:/takx_install"},
)

REQUIRED_CI_JOBS: tuple[str, ...] = (
    "Linux x64 (GCC)",
    "Linux x64 (Clang)",
    "Linux ARM64 (GCC)",
    "Linux x86 32-bit (GCC)",
    "macOS ARM64",
    "Windows x64 (MSVC)",
    "Windows x86 (MSVC)",
    "Linux ASan + UBSan Fuzzing (Clang)",
    "Code Quality (Docs, Format, Tidy, README Build Commands)",
    "Code Coverage (Linux Clang llvm-cov)",
    "Library Consumer (find_package - Linux x64)",
    "Library Consumer (find_package - macOS ARM64)",
    "Library Consumer (find_package - Windows x64)",
    "Library Consumer (FetchContent - Linux x64)",
    "Library Consumer (FetchContent - macOS ARM64)",
    "Library Consumer (FetchContent - Windows x64)",
    "Published Release Notes Check",
)

REQUIRED_MATRIX_COMPAT_JOBS: tuple[str, ...] = (
    "Encoder Matrix Shard 0/3 (Linux + Wine)",
    "Encoder Matrix Shard 1/3 (Linux + Wine)",
    "Encoder Matrix Shard 2/3 (Linux + Wine)",
    "Decoder, Loud Stereo & Integrity Matrix (Linux + Wine)",
)

REQUIRED_CODEQL_JOBS: tuple[str, ...] = ("Analyze (C++)",)

REQUIRED_BENCH_JOBS: tuple[str, ...] = (
    "Public Corpus Benchmark (v1, ubuntu-24.04)",
    "Public Corpus Benchmark (v2 shard 1/2, ubuntu-24.04)",
    "Public Corpus Benchmark (v2 shard 2/2, ubuntu-24.04)",
    "Merge & Verify Corpus v2 Benchmark",
    "Compare Corpus Bytes (v1, ubuntu-24.04)",
    "Compare Corpus Bytes (v2, ubuntu-24.04)",
)

WORKFLOW_FILE_TO_NAME: dict[str, str] = {
    "ci.yml": "Build & Test",
    "matrix_compat.yml": "TAK 2.3.3 Reference Compatibility",
    "codeql.yml": "CodeQL",
    "bench.yml": "Public Corpus Benchmark",
}

WORKFLOW_NAME_TO_FILE: dict[str, str] = {v: k for k, v in WORKFLOW_FILE_TO_NAME.items()}


def normalize_workflow_key(workflow: str) -> str:
    w = workflow.strip()
    if w in WORKFLOW_FILE_TO_NAME:
        return w
    if w in WORKFLOW_NAME_TO_FILE:
        return WORKFLOW_NAME_TO_FILE[w]
    raise ValueError(f"Unknown workflow: {workflow!r}")


def is_doc_path(path: str) -> bool:
    """Return True iff normalized POSIX path is a Markdown file or under docs/."""
    p = path.strip().replace("\\", "/")
    while p.startswith("./"):
        p = p[2:]
    if not p:
        return False
    return p.endswith(".md") or p.startswith("docs/")


def detect_docs_only(base_sha: str, head_sha: str, repo_root: pathlib.Path = ROOT) -> bool:
    """Return True iff the diff between base and head is non-empty and doc-only."""
    rng = f"{base_sha}...{head_sha}" if base_sha else "origin/main...HEAD"
    proc = subprocess.run(
        ["git", "diff", "--name-only", rng],
        cwd=str(repo_root),
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        return False
    files = [ln.strip() for ln in proc.stdout.splitlines() if ln.strip()]
    return bool(files) and all(is_doc_path(f) for f in files)


def _step_succeeded(job: dict[str, Any], step_name: str) -> bool:
    steps = job.get("steps") or []
    for st in steps:
        if str(st.get("name", "")) == step_name:
            return st.get("conclusion") == "success"
    return False


def is_full_workflow_run(
    workflow: str,
    jobs: list[dict[str, Any]],
    artifacts: list[dict[str, Any]] | None = None,
) -> tuple[bool, str]:
    """Return (True, '') iff ``jobs`` (and ``artifacts`` for ci.yml) prove a FULL passing run."""
    key = normalize_workflow_key(workflow)
    by_name: dict[str, dict[str, Any]] = {}
    for j in jobs:
        name = str(j.get("name", ""))
        if name:
            by_name[name] = j

    def _require_jobs(req: tuple[str, ...]) -> str | None:
        for name in req:
            j = by_name.get(name)
            if j is None:
                return f"missing job '{name}'"
            if j.get("conclusion") != "success":
                return f"job '{name}' conclusion={j.get('conclusion')!r}"
        return None

    if key == "ci.yml":
        err = _require_jobs(REQUIRED_CI_JOBS)
        if err:
            return False, err
        if not _step_succeeded(by_name["macOS ARM64"], "Run CTest (All Local Suites)"):
            return False, "macOS ARM64 step 'Run CTest (All Local Suites)' did not succeed"
        if not _step_succeeded(
            by_name["Code Quality (Docs, Format, Tidy, README Build Commands)"],
            "Run clang-tidy",
        ):
            return False, "Code Quality step 'Run clang-tidy' did not succeed"
        if artifacts is not None:
            has_cov = any(
                a.get("name") == "llvm-cov-report" and not a.get("expired", False)
                for a in artifacts
            )
            if not has_cov:
                return False, "missing non-expired artifact 'llvm-cov-report'"
        return True, ""

    if key == "matrix_compat.yml":
        err = _require_jobs(REQUIRED_MATRIX_COMPAT_JOBS)
        if err:
            return False, err
        dec_job = by_name["Decoder, Loud Stereo & Integrity Matrix (Linux + Wine)"]
        if not _step_succeeded(dec_job, "Decoder Matrix (Reference Takc.exe -> takc)"):
            return False, "Decoder Matrix step did not succeed"
        return True, ""

    if key == "codeql.yml":
        err = _require_jobs(REQUIRED_CODEQL_JOBS)
        if err:
            return False, err
        if not _step_succeeded(by_name["Analyze (C++)"], "Perform CodeQL Analysis"):
            return False, "Analyze (C++) step 'Perform CodeQL Analysis' did not succeed"
        return True, ""

    if key == "bench.yml":
        err = _require_jobs(REQUIRED_BENCH_JOBS)
        if err:
            return False, err
        return True, ""

    return False, f"unsupported workflow {key!r}"


def _git_tree(ref: str, repo_root: pathlib.Path = ROOT) -> str | None:
    proc = subprocess.run(
        ["git", "rev-parse", "--verify", "--quiet", f"{ref}^{{tree}}"],
        cwd=str(repo_root),
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        return None
    val = proc.stdout.strip()
    return val if val else None


def find_same_tree_full_run(
    repo: str,
    workflow: str,
    target_sha: str,
    current_run_id: int | None,
    *,
    tree_fn: Callable[[str], str | None],
    list_runs_fn: Callable[[], list[dict[str, Any]]],
    list_jobs_fn: Callable[[int], list[dict[str, Any]]],
    list_artifacts_fn: Callable[[int], list[dict[str, Any]]],
    fetch_pr_refs_fn: Callable[[], None] | None = None,
) -> tuple[int | None, str]:
    """Find a completed FULL passing run of ``workflow`` on a commit with the same git tree."""
    key = normalize_workflow_key(workflow)
    target_tree = tree_fn(target_sha)
    if not target_tree:
        return None, ""
    candidates = list_runs_fn()
    fetched = False
    for r in candidates:
        rid = int(r.get("id") or 0)
        if rid <= 0 or (current_run_id is not None and rid == current_run_id):
            continue
        if r.get("status") != "completed" or r.get("conclusion") != "success":
            continue
        head_sha = str(r.get("head_sha") or "")
        if not head_sha:
            continue
        rtree = tree_fn(head_sha)
        if rtree is None and not fetched and fetch_pr_refs_fn is not None:
            fetched = True
            fetch_pr_refs_fn()
            rtree = tree_fn(head_sha)
        if rtree != target_tree:
            continue
        jobs = list_jobs_fn(rid)
        arts = list_artifacts_fn(rid) if key == "ci.yml" else None
        ok, _ = is_full_workflow_run(key, jobs, arts)
        if ok:
            return rid, str(r.get("html_url") or "")
    return None, ""


def _build_ci_matrices(run_mode: str, is_draft: bool) -> tuple[bool, bool, dict[str, Any], dict[str, Any]]:
    if run_mode == "full":
        builds = [{**row, "run_job": True} for row in CI_BUILD_MATRIX]
        consumers = [{**row, "run_job": True} for row in CI_CONSUMER_MATRIX]
        return True, True, {"include": builds}, {"include": consumers}
    if run_mode == "draft":
        builds = [{**row, "run_job": True} for row in CI_BUILD_MATRIX if row["name"] in CI_DRAFT_BUILD_NAMES]
        return True, False, {"include": builds}, {"include": []}
    if run_mode == "docs_only" and not is_draft:
        builds = [{**row, "os": "ubuntu-24.04", "run_job": False} for row in CI_BUILD_MATRIX]
        consumers = [{**row, "os": "ubuntu-24.04", "run_job": False} for row in CI_CONSUMER_MATRIX]
        return True, True, {"include": builds}, {"include": consumers}
    return False, False, {"include": []}, {"include": []}


def decide_plan(
    workflow: str,
    event: str,
    is_draft: bool,
    ref: str,
    docs_only: bool,
    same_tree_run_id: int | None = None,
) -> dict[str, str]:
    key = normalize_workflow_key(workflow)
    is_main_push = event == "push" and ref in ("refs/heads/main", "refs/heads/master")

    if is_main_push and same_tree_run_id is not None:
        run_mode = "skip_same_tree"
    elif event == "pull_request" and docs_only:
        run_mode = "docs_only"
    elif event == "pull_request" and is_draft:
        run_mode = "draft"
    else:
        run_mode = "full"

    out: dict[str, str] = {
        "run_mode": run_mode,
        "same_tree_run_id": str(same_tree_run_id) if same_tree_run_id is not None else "",
    }
    if key == "ci.yml":
        rb, rc, bm, cm = _build_ci_matrices(run_mode, is_draft)
        out["run_build_matrix"] = "true" if rb else "false"
        out["run_consumer_matrix"] = "true" if rc else "false"
        out["build_matrix"] = json.dumps(bm, separators=(",", ":"))
        out["consumer_matrix"] = json.dumps(cm, separators=(",", ":"))
    elif key == "matrix_compat.yml":
        run_enc_mat = (run_mode == "full") or (run_mode == "docs_only" and not is_draft)
        out["run_encoder_matrix"] = "true" if run_enc_mat else "false"
        out["run_encoder_steps"] = "true" if run_mode == "full" else "false"
    return out


def _gh_api_json(endpoint: str) -> dict[str, Any]:
    proc = subprocess.run(
        ["gh", "api", endpoint],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        return {}
    try:
        data = json.loads(proc.stdout)
        return data if isinstance(data, dict) else {}
    except Exception:
        return {}


def _make_full_jobs(names: tuple[str, ...], extra_steps: dict[str, list[str]] | None = None) -> list[dict[str, Any]]:
    extra_steps = extra_steps or {}
    out: list[dict[str, Any]] = []
    for n in names:
        steps = [{"name": s, "conclusion": "success"} for s in extra_steps.get(n, [])]
        out.append({"name": n, "conclusion": "success", "steps": steps})
    return out


def run_self_test() -> int:
    passed = 0
    failed = 0

    def check(label: str, cond: bool, detail: str = "") -> None:
        nonlocal passed, failed
        if cond:
            passed += 1
            print(f"  [PASS] {label}")
        else:
            failed += 1
            print(f"  [FAIL] {label}: {detail}", file=sys.stderr)

    # is_doc_path
    check("doc_readme", is_doc_path("README.md"))
    check("doc_nested_dir", is_doc_path("docs/VERIFICATION.md"))
    check("doc_asset_json", is_doc_path("docs/assets/benchmark_public.json"))
    check("doc_dot_slash", is_doc_path("./CHANGELOG.md"))
    check("nondoc_src", not is_doc_path("src/takx/takx_nlms.cpp"))
    check("nondoc_tool", not is_doc_path("tools/ci_plan.py"))
    check("nondoc_workflow", not is_doc_path(".github/workflows/ci.yml"))
    check("nondoc_empty", not is_doc_path(""))

    # is_full_workflow_run
    ci_extra = {
        "macOS ARM64": ["Run CTest (All Local Suites)"],
        "Code Quality (Docs, Format, Tidy, README Build Commands)": ["Run clang-tidy"],
    }
    ci_full_jobs = _make_full_jobs(REQUIRED_CI_JOBS, ci_extra)
    ci_arts = [{"name": "llvm-cov-report", "expired": False}]
    check("full_ci_ok", is_full_workflow_run("ci.yml", ci_full_jobs, ci_arts)[0])

    ci_draft_jobs = [j for j in ci_full_jobs if j["name"] in ("Linux x64 (GCC)", "Windows x64 (MSVC)", "Code Quality (Docs, Format, Tidy, README Build Commands)")]
    check("full_ci_reject_draft", not is_full_workflow_run("ci.yml", ci_draft_jobs, ci_arts)[0])

    ci_stub_jobs = _make_full_jobs(REQUIRED_CI_JOBS, {"macOS ARM64": ["Skipped (docs-only PR)"]})
    check("full_ci_reject_docs_stub", not is_full_workflow_run("ci.yml", ci_stub_jobs, ci_arts)[0])

    check("full_ci_reject_expired_cov", not is_full_workflow_run("ci.yml", ci_full_jobs, [{"name": "llvm-cov-report", "expired": True}])[0])
    check("full_ci_reject_missing_cov", not is_full_workflow_run("ci.yml", ci_full_jobs, [])[0])

    mc_jobs = _make_full_jobs(
        REQUIRED_MATRIX_COMPAT_JOBS,
        {"Decoder, Loud Stereo & Integrity Matrix (Linux + Wine)": ["Decoder Matrix (Reference Takc.exe -> takc)"]},
    )
    check("full_mc_ok", is_full_workflow_run("matrix_compat.yml", mc_jobs)[0])
    mc_stub = _make_full_jobs(REQUIRED_MATRIX_COMPAT_JOBS)
    check("full_mc_reject_stub", not is_full_workflow_run("matrix_compat.yml", mc_stub)[0])

    cql_jobs = _make_full_jobs(REQUIRED_CODEQL_JOBS, {"Analyze (C++)": ["Perform CodeQL Analysis"]})
    check("full_codeql_ok", is_full_workflow_run("codeql.yml", cql_jobs)[0])
    check("full_codeql_reject_stub", not is_full_workflow_run("codeql.yml", _make_full_jobs(REQUIRED_CODEQL_JOBS))[0])

    bench_jobs = _make_full_jobs(REQUIRED_BENCH_JOBS)
    check("full_bench_ok", is_full_workflow_run("bench.yml", bench_jobs)[0])
    check("full_bench_reject_incomplete", not is_full_workflow_run("bench.yml", bench_jobs[:-1])[0])

    # decide_plan across all 6 modes
    p = decide_plan("ci.yml", "pull_request", True, "refs/pull/1/merge", False)
    bm = json.loads(p["build_matrix"])["include"]
    cm = json.loads(p["consumer_matrix"])["include"]
    check("plan_draft_code_ci", p["run_mode"] == "draft" and len(bm) == 2 and len(cm) == 0 and p["run_consumer_matrix"] == "false")

    p = decide_plan("ci.yml", "pull_request", False, "refs/pull/1/merge", False)
    bm = json.loads(p["build_matrix"])["include"]
    cm = json.loads(p["consumer_matrix"])["include"]
    check("plan_ready_code_ci", p["run_mode"] == "full" and len(bm) == 7 and len(cm) == 3 and all(x["run_job"] for x in bm))

    p = decide_plan("ci.yml", "pull_request", True, "refs/pull/1/merge", True)
    check("plan_draft_docs_ci", p["run_mode"] == "docs_only" and p["run_build_matrix"] == "false" and p["run_consumer_matrix"] == "false")

    p = decide_plan("ci.yml", "pull_request", False, "refs/pull/1/merge", True)
    bm = json.loads(p["build_matrix"])["include"]
    cm = json.loads(p["consumer_matrix"])["include"]
    check(
        "plan_ready_docs_ci",
        p["run_mode"] == "docs_only"
        and p["run_build_matrix"] == "true"
        and len(bm) == 7
        and all(x["os"] == "ubuntu-24.04" and not x["run_job"] for x in bm)
        and len(cm) == 3
        and all(x["os"] == "ubuntu-24.04" and not x["run_job"] for x in cm),
    )

    p = decide_plan("ci.yml", "push", False, "refs/heads/main", False, same_tree_run_id=12345)
    check("plan_main_same_tree", p["run_mode"] == "skip_same_tree" and p["same_tree_run_id"] == "12345" and p["run_build_matrix"] == "false")

    p = decide_plan("ci.yml", "push", False, "refs/heads/main", False, same_tree_run_id=None)
    check("plan_main_new_tree", p["run_mode"] == "full" and p["run_build_matrix"] == "true")

    pmc_ready_docs = decide_plan("matrix_compat.yml", "pull_request", False, "refs/pull/1/merge", True)
    check("plan_mc_ready_docs", pmc_ready_docs["run_encoder_matrix"] == "true" and pmc_ready_docs["run_encoder_steps"] == "false")

    # find_same_tree_full_run rejects draft/stub and selects full run
    rid, _ = find_same_tree_full_run(
        "o/r",
        "ci.yml",
        "head_main",
        999,
        tree_fn=lambda ref: {"head_main": "tree1", "pr_draft": "tree1", "pr_full": "tree1", "other": "tree2"}.get(ref),
        list_runs_fn=lambda: [
            {"id": 999, "status": "completed", "conclusion": "success", "head_sha": "head_main", "html_url": "u0"},
            {"id": 100, "status": "completed", "conclusion": "success", "head_sha": "pr_draft", "html_url": "u1"},
            {"id": 101, "status": "completed", "conclusion": "success", "head_sha": "other", "html_url": "u2"},
            {"id": 102, "status": "completed", "conclusion": "success", "head_sha": "pr_full", "html_url": "u3"},
        ],
        list_jobs_fn=lambda r: ci_draft_jobs if r == 100 else ci_full_jobs,
        list_artifacts_fn=lambda r: ci_arts,
    )
    check("same_tree_selects_full_only", rid == 102, f"got rid={rid}")

    print(f"SUMMARY [ci_plan_self_test]: PASS={passed}, FAIL={failed}, TOTAL={passed + failed}")
    return 0 if failed == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser(description="CI budget planner and same-tree full-run detector")
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--workflow", default="")
    ap.add_argument("--event", default="")
    ap.add_argument("--draft", default="false")
    ap.add_argument("--ref", default="")
    ap.add_argument("--sha", default="")
    ap.add_argument("--base-sha", default="")
    ap.add_argument("--repo", default="")
    ap.add_argument("--run-id", default="")
    ap.add_argument("--github-output", default="")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    if not args.workflow or not args.event or not args.ref:
        print("ERROR: --workflow, --event, and --ref are required", file=sys.stderr)
        return 2

    is_draft = args.draft.strip().lower() == "true"
    docs_only = False
    if args.event == "pull_request":
        docs_only = detect_docs_only(args.base_sha.strip(), args.sha.strip() or "HEAD")

    same_tree_id: int | None = None
    same_tree_url = ""
    is_main_push = args.event == "push" and args.ref in ("refs/heads/main", "refs/heads/master")
    if is_main_push and args.repo and args.sha:
        wf_file = normalize_workflow_key(args.workflow)
        cur_rid = int(args.run_id) if args.run_id.strip().isdigit() else None

        def _fetch_pr_refs() -> None:
            subprocess.run(
                ["git", "fetch", "--no-tags", "--quiet", "origin", "+refs/pull/*/head:refs/remotes/origin/pr/*"],
                cwd=str(ROOT),
                capture_output=True,
                check=False,
            )

        same_tree_id, same_tree_url = find_same_tree_full_run(
            args.repo,
            wf_file,
            args.sha.strip(),
            cur_rid,
            tree_fn=lambda r: _git_tree(r),
            list_runs_fn=lambda: list(
                _gh_api_json(f"repos/{args.repo}/actions/workflows/{wf_file}/runs?status=success&per_page=30").get(
                    "workflow_runs", []
                )
            ),
            list_jobs_fn=lambda rid: list(
                _gh_api_json(f"repos/{args.repo}/actions/runs/{rid}/jobs?per_page=100").get("jobs", [])
            ),
            list_artifacts_fn=lambda rid: list(
                _gh_api_json(f"repos/{args.repo}/actions/runs/{rid}/artifacts?per_page=100").get("artifacts", [])
            ),
            fetch_pr_refs_fn=_fetch_pr_refs,
        )
        if same_tree_id is not None:
            ttree = _git_tree(args.sha.strip()) or ""
            print(f"SAME-TREE FULL RUN FOUND: {same_tree_id} ({same_tree_url}) tree={ttree}")
        else:
            print(f"No same-tree full run found for {wf_file} on {args.sha.strip()[:12]}; running full workflow.")

    plan = decide_plan(args.workflow, args.event, is_draft, args.ref, docs_only, same_tree_id)
    print(f"CI plan ({args.workflow}): run_mode={plan['run_mode']} docs_only={docs_only} draft={is_draft}")

    gh_out = args.github_output or os.environ.get("GITHUB_OUTPUT", "")
    if gh_out:
        with open(gh_out, "a", encoding="utf-8") as fh:
            for k, v in plan.items():
                fh.write(f"{k}={v}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
