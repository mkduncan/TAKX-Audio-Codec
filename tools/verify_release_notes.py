#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Strict release-gate checker, cited-run verifier, and release-notes generator.

Used by `.github/workflows/release.yml` to enforce the repository release gate:
1. Every required workflow (`Build & Test`, `TAK 2.3.3 Reference Compatibility`,
   `CodeQL`, `Public Corpus Benchmark` on `main`/`master`, and
   `Public Corpus Timing Ratio`) must have completed and succeeded on `TARGET_SHA`.
2. Required release-note figures (`llvm-cov-report` -> `coverage_summary.json` and
   `public-corpus-timing-ratio-v1` -> `timing_ratios.json`) must exist and parse
   cleanly; missing runs, artifacts, or fields ALWAYS fail (never silently omit).
3. Every GitHub Actions run ID — whether cited as an `actions/runs/<id>` URL or
   as a bare numeric run ID — in the generated release notes, `README.md`,
   `CHANGELOG.md`, `CMakeLists.txt`, `.github/workflows/*.yml`, top-level
   `docs/assets/*.json`, `tools/public_corpus*.json`, and `docs/VERIFICATION.md`
   must exist on GitHub and match the git tree of the commit described beside it
   (or the table row / section / tag / JSON `"commit"` field).
   In non-ledger files, every cited run MUST have succeeded (no failed or
   cancelled runs permitted). In `docs/VERIFICATION.md`
   (which is required by standing rules to log failed, cancelled, and re-run
   workflows), a non-successful run is permitted ONLY when its clause or ledger
   row explicitly labels it as failed/cancelled/superseded/incomplete (e.g.
   `FAIL`, `cancelled`, `superseded`, `infra cancel`, `attempts/1`, or `k/n`
   with `k < n`).
4. Where fuzzed source paths changed between the previous release tag and
   `TARGET_SHA`, passing `Scheduled libFuzzer Fuzzing` run(s) whose exact
   `head_sha == TARGET_SHA` must cover every affected fuzz target (including
   shared core and decoder targets), with downloaded non-expired log artifacts
   free of crash/timeout/oom/leak files proving real fuzz duration and coverage:
   >= 1800 s (max worker per shard) plus >= 100 multi-frame and >= 100 stereo/wide
   (>= 2 ch) multi-frame inputs per preset for `fuzz_takx_encode`, and >= 600 s
   with a libFuzzer `DONE` line and `runs > 0` for every other mapped target.
5. Generated release notes are checked for ASCII control characters and common
   UTF-8-as-Latin-1/CP1252 mojibake sequences (e.g. `â€”`).

Run `--mode self-test` (used by `release.yml` dry-runs and local verification) to
prove every failure condition exits non-zero.
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from datetime import datetime, timezone
from typing import Callable

_SCRIPT_DIR = str(pathlib.Path(__file__).resolve().parent)
if _SCRIPT_DIR not in sys.path:
    sys.path.insert(0, _SCRIPT_DIR)
from check_docs import check_hosted_runner_times_text  # noqa: E402
from check_fuzz_encode_stats import check_logs as check_encode_fuzz_logs  # noqa: E402
from ci_plan import (  # noqa: E402
    REQUIRED_BENCH_JOBS,
    REQUIRED_CI_JOBS,
    REQUIRED_CODEQL_JOBS,
    REQUIRED_MATRIX_COMPAT_JOBS,
    is_full_workflow_run,
)

REQUIRED_PUSH_WORKFLOWS = (
    "Build & Test",
    "TAK 2.3.3 Reference Compatibility",
    "CodeQL",
    "Public Corpus Benchmark",
)

TIMING_WORKFLOW = "Public Corpus Timing Ratio"
FUZZ_WORKFLOW = "Scheduled libFuzzer Fuzzing"
COV_ARTIFACT = "llvm-cov-report"
TIMING_ARTIFACT = "public-corpus-timing-ratio-v1"
COVERAGE_PARTS = ("lines", "functions", "regions", "branches")
PUBLISHED_COVERAGE_RE = re.compile(r"\*\*Tagged-Commit Coverage .*?:\*\* " + ".*?".join(rf"{p} `([\d.]+)%`" for p in COVERAGE_PARTS))
SEMVER_TAG_RE = re.compile(r"^v(\d+)\.(\d+)\.(\d+)$")

ALL_FUZZ_TARGETS = (
    "fuzz_takx_encode",
    "fuzz_takx_decode",
    "fuzz_takxc_decode",
    "fuzz_takx_c_decode",
    "fuzz_tak_decode",
    "fuzz_io_containers",
    "fuzz_tags",
)
MIN_FUZZ_SECONDS = 600
MIN_ENCODE_FUZZ_SECONDS = 1800
MIN_ENCODE_MULTIFRAME_PER_PRESET = 100
MIN_ENCODE_STEREO_MULTIFRAME_PER_PRESET = 100
CRASH_ARTIFACT_TOKENS = ("crash-", "timeout-", "oom-", "leak-")
FUZZ_DONE_SEC_RE = re.compile(r"\bDone\s+(\d+)\s+runs\s+in\s+(\d+)\s+second\(s\)")
FUZZ_DONE_LINE_RE = re.compile(r"#\d+\s+DONE\s+.*")

RUN_URL_RE = re.compile(r"https://github\.com/[^/\s)]+/[^/\s)]+/actions/runs/(\d+)(/attempts/(\d+))?")
BARE_RUN_WORD_RE = re.compile(r"\bruns?\s+[`]?(\d{9,13})[`]?", re.IGNORECASE)
# Bare 10-11 digit run IDs (GitHub Actions workflow run IDs are 10-11 digits; job IDs are 12+ digits).
BARE_ID_RE = re.compile(r"(?<![0-9A-Za-z,_])(\d{10,11})(?![0-9A-Za-z,])")
HEX_SHA_RE = re.compile(r"\b([0-9a-f]{7,40})\b")
TAG_REF_RE = re.compile(r"\b(v\d+\.\d+\.\d+)\b")
HEADING_RE = re.compile(r"^#{1,6}\s+(.*)$")
CHANGELOG_HEADING_DATE_RE = re.compile(r"^## \[(\d+\.\d+\.\d+)\]\s*-\s*(\d{4}-\d{2}-\d{2})\b", re.MULTILINE)
# Historical pre-release/superseded headings retained verbatim in CHANGELOG.md without GitHub Releases:
# 2.0.0 (initial commit 3a662e8) and 2.2.0 (tagged 4d1a96f, left unpublished; superseded by 2.2.1).
LEGACY_UNPUBLISHED_DATED_VERSIONS = frozenset({"2.0.0", "2.2.0"})
JOB_RATIO_RE = re.compile(r"\b(\d+)/(\d+)\b")

FAILURE_LABEL_RE = re.compile(
    r"\b(fail|fails|failed|failure|cancel|cancelled|canceled|superseded|mismatch|non-archive|"
    r"timeout|timed\s+out|oom|infra\s+cancel|skipped|aborted|error|rejected|broken|revert\s+proof|"
    r"att\s*1|attempt\s*1)\b|/attempts/\d+",
    re.IGNORECASE,
)

MOJIBAKE_TOKENS = (
    "\u00e2\u20ac\u201d",  # â€”
    "\u00e2\u20ac\u201c",  # â€“
    "\u00e2\u20ac\u2122",  # â€™
    "\u00e2\u20ac\u0153",  # â€œ
    "\u00e2\u20ac\u009d",  # â€<9d>
    "\u00c3\u2014",        # Ã—
    "\u00c2\u00a7",        # Â§
    "\u00c2\u00b7",        # Â·
    "\ufffd",              # replacement char
)


@dataclass
class RunInfo:
    run_id: int
    name: str
    status: str
    conclusion: str | None
    head_sha: str
    head_branch: str
    created_at: str
    html_url: str


@dataclass
class Citation:
    run_id: int
    source_label: str
    clause: str
    row_or_heading: str
    is_attempt_url: bool = False
    parent_prefix: str = ""


class Provider:
    """Abstraction over `gh api`, `gh run download`, and `git` for unit self-testing."""

    def preload_runs(self, repo: str) -> None:
        pass

    def list_runs_for_sha(self, repo: str, sha: str) -> list[RunInfo]:
        raise NotImplementedError

    def get_run(self, repo: str, run_id: int) -> RunInfo | None:
        raise NotImplementedError

    def list_artifacts(self, repo: str, run_id: int) -> list[dict]:
        raise NotImplementedError

    def list_jobs(self, repo: str, run_id: int) -> list[dict]:
        raise NotImplementedError

    def list_recent_runs(self, repo: str) -> list[RunInfo]:
        return []

    def download_artifact(self, repo: str, run_id: int, name: str, dest: pathlib.Path) -> bool:
        raise NotImplementedError

    def tree_for_ref(self, ref: str) -> str | None:
        raise NotImplementedError

    def is_valid_commit_ref(self, ref: str) -> bool:
        return self.tree_for_ref(ref) is not None

    def previous_release_tag(self, current_tag: str) -> str | None:
        raise NotImplementedError

    def changed_files_between(self, base_ref: str, head_ref: str) -> list[str]:
        raise NotImplementedError

    def list_releases(self, repo: str) -> dict[str, str]:
        """Return mapping {tag_name: 'YYYY-MM-DD' UTC publication date} for published GitHub Releases."""
        raise NotImplementedError

    def get_release_body(self, repo: str, tag: str) -> str | None:
        """Return published GitHub Release markdown body for `tag`, or None if missing/draft."""
        raise NotImplementedError

    def utc_today(self) -> str:
        """Return current UTC date as 'YYYY-MM-DD'."""
        raise NotImplementedError

    def tag_utc_date(self, tag: str) -> str | None:
        """Return the UTC 'YYYY-MM-DD' date of git tag `tag`, or None if absent locally."""
        raise NotImplementedError


class LiveProvider(Provider):
    def __init__(self, repo_root: pathlib.Path, repo: str = "") -> None:
        self.repo_root = repo_root
        self.repo = repo
        self._run_cache: dict[int, RunInfo | None] = {}
        self._jobs_cache: dict[int, list[dict]] = {}
        self._arts_cache: dict[int, list[dict]] = {}
        self._tree_cache: dict[str, str | None] = {}
        self._release_body_cache: dict[str, str | None] = {}
        self._preloaded = False

    @staticmethod
    def _to_run(r: dict) -> RunInfo:
        return RunInfo(
            run_id=int(r["id"]),
            name=str(r.get("name", "")),
            status=str(r.get("status", "")),
            conclusion=r.get("conclusion"),
            head_sha=str(r.get("head_sha", "")),
            head_branch=str(r.get("head_branch", "")),
            created_at=str(r.get("created_at", "")),
            html_url=str(r.get("html_url", "")),
        )

    def preload_runs(self, repo: str) -> None:
        if self._preloaded:
            return
        self._preloaded = True
        for page in range(1, 20):
            proc = subprocess.run(
                ["gh", "api", f"repos/{repo}/actions/runs?per_page=100&page={page}"],
                capture_output=True,
                text=True,
            )
            if proc.returncode != 0:
                break
            wrs = json.loads(proc.stdout).get("workflow_runs", [])
            if not wrs:
                break
            for r in wrs:
                info = self._to_run(r)
                self._run_cache[info.run_id] = info
            if len(wrs) < 100:
                break

    def list_runs_for_sha(self, repo: str, sha: str) -> list[RunInfo]:
        out = subprocess.check_output(
            ["gh", "api", f"repos/{repo}/actions/runs?head_sha={sha}&per_page=100"],
            text=True,
        )
        runs = [self._to_run(r) for r in json.loads(out).get("workflow_runs", [])]
        for r in runs:
            self._run_cache[r.run_id] = r
        return runs

    def get_run(self, repo: str, run_id: int) -> RunInfo | None:
        if run_id in self._run_cache:
            return self._run_cache[run_id]
        proc = subprocess.run(
            ["gh", "api", f"repos/{repo}/actions/runs/{run_id}"],
            capture_output=True,
            text=True,
        )
        if proc.returncode != 0:
            self._run_cache[run_id] = None
            return None
        info = self._to_run(json.loads(proc.stdout))
        self._run_cache[run_id] = info
        return info

    def list_artifacts(self, repo: str, run_id: int) -> list[dict]:
        if run_id in self._arts_cache:
            return list(self._arts_cache[run_id])
        out = subprocess.check_output(
            ["gh", "api", f"repos/{repo}/actions/runs/{run_id}/artifacts?per_page=100"],
            text=True,
        )
        arts = list(json.loads(out).get("artifacts", []))
        self._arts_cache[run_id] = arts
        return list(arts)

    def list_jobs(self, repo: str, run_id: int) -> list[dict]:
        if run_id in self._jobs_cache:
            return list(self._jobs_cache[run_id])
        out = subprocess.check_output(
            ["gh", "api", f"repos/{repo}/actions/runs/{run_id}/jobs?per_page=100"],
            text=True,
        )
        jobs = list(json.loads(out).get("jobs", []))
        self._jobs_cache[run_id] = jobs
        return list(jobs)

    def list_recent_runs(self, repo: str) -> list[RunInfo]:
        self.preload_runs(repo)
        return [r for r in self._run_cache.values() if r is not None]

    def download_artifact(self, repo: str, run_id: int, name: str, dest: pathlib.Path) -> bool:
        dest.mkdir(parents=True, exist_ok=True)
        proc = subprocess.run(
            ["gh", "run", "download", str(run_id), "--repo", repo, "--name", name, "--dir", str(dest)],
            capture_output=True,
            text=True,
        )
        return proc.returncode == 0

    def tree_for_ref(self, ref: str) -> str | None:
        if ref in self._tree_cache:
            return self._tree_cache[ref]
        proc = subprocess.run(
            ["git", "rev-parse", "--verify", "--quiet", f"{ref}^{{tree}}"],
            cwd=str(self.repo_root),
            capture_output=True,
            text=True,
        )
        if proc.returncode == 0:
            val = proc.stdout.strip()
            self._tree_cache[ref] = val
            return val
        # Fallback to GitHub Commits API for commits on closed/deleted PR branches (e.g. refs/pull/N/head)
        # or Dependabot pre-rebase commits that are not fetched by `actions/checkout` default refspecs.
        val = None
        if self.repo and re.fullmatch(r"[0-9a-f]{7,40}|v\d+\.\d+\.\d+", ref):
            # Avoid querying pure-alpha 7-char English words that happen to be valid hex.
            if not re.fullmatch(r"[a-f]{7,10}", ref):
                api = subprocess.run(
                    ["gh", "api", f"repos/{self.repo}/commits/{ref}", "--jq", ".commit.tree.sha"],
                    capture_output=True,
                    text=True,
                )
                if api.returncode == 0:
                    cand = api.stdout.strip()
                    if re.fullmatch(r"[0-9a-f]{40}", cand):
                        val = cand
        self._tree_cache[ref] = val
        return val

    def previous_release_tag(self, current_tag: str) -> str | None:
        cur_m = SEMVER_TAG_RE.match(current_tag)
        if not cur_m:
            return None
        cur_ver = tuple(int(g) for g in cur_m.groups())
        proc = subprocess.run(
            ["git", "tag", "--list", "v*.*.*"],
            cwd=str(self.repo_root),
            capture_output=True,
            text=True,
        )
        if proc.returncode != 0:
            return None
        cands: list[tuple[tuple[int, int, int], str]] = []
        for line in proc.stdout.splitlines():
            t = line.strip()
            m = SEMVER_TAG_RE.match(t)
            if not m:
                continue
            ver = tuple(int(g) for g in m.groups())
            if ver < cur_ver:
                cands.append((ver, t))
        if not cands:
            return None
        cands.sort(key=lambda item: item[0], reverse=True)
        return cands[0][1]

    def changed_files_between(self, base_ref: str, head_ref: str) -> list[str]:
        proc = subprocess.run(
            ["git", "diff", "--name-only", f"{base_ref}..{head_ref}"],
            cwd=str(self.repo_root),
            capture_output=True,
            text=True,
        )
        if proc.returncode != 0:
            raise RuntimeError(f"git diff --name-only {base_ref}..{head_ref} failed: {proc.stderr.strip()}")
        return [ln.strip().replace("\\", "/") for ln in proc.stdout.splitlines() if ln.strip()]

    def list_releases(self, repo: str) -> dict[str, str]:
        out: dict[str, str] = {}
        proc = subprocess.run(
            ["gh", "api", f"repos/{repo}/releases?per_page=100"],
            capture_output=True,
            text=True,
        )
        if proc.returncode != 0:
            raise RuntimeError(f"gh api repos/{repo}/releases failed: {proc.stderr.strip()}")
        for rel in json.loads(proc.stdout):
            if rel.get("draft"):
                continue
            tag = str(rel.get("tag_name", "")).strip()
            pub = str(rel.get("published_at") or "").strip()
            if tag and len(pub) >= 10:
                out[tag] = pub[:10]
        return out

    def get_release_body(self, repo: str, tag: str) -> str | None:
        key = f"{repo}@{tag}"
        if key in self._release_body_cache:
            return self._release_body_cache[key]
        proc = subprocess.run(
            ["gh", "api", f"repos/{repo}/releases/tags/{tag}"],
            capture_output=True,
            text=True,
        )
        if proc.returncode != 0:
            self._release_body_cache[key] = None
            return None
        rel = json.loads(proc.stdout)
        if rel.get("draft"):
            self._release_body_cache[key] = None
            return None
        body = str(rel.get("body") or "")
        self._release_body_cache[key] = body
        return body

    def utc_today(self) -> str:
        return datetime.now(timezone.utc).strftime("%Y-%m-%d")

    def tag_utc_date(self, tag: str) -> str | None:
        proc = subprocess.run(
            ["git", "for-each-ref", "--format=%(creatordate:unix)", f"refs/tags/{tag}"],
            cwd=str(self.repo_root),
            capture_output=True,
            text=True,
        )
        if proc.returncode != 0:
            return None
        raw = proc.stdout.strip()
        if not raw or not raw.isdigit():
            return None
        return datetime.fromtimestamp(int(raw), tz=timezone.utc).strftime("%Y-%m-%d")


def required_fuzz_targets_for_paths(changed_paths: list[str]) -> dict[str, list[str]]:
    """Map every fuzzed repository path (encoders, decoders, C API, IO, harnesses) to libFuzzer targets."""
    reqs: dict[str, list[str]] = {}

    def add(targets: tuple[str, ...], path: str) -> None:
        for target in targets:
            bucket = reqs.setdefault(target, [])
            if path not in bucket:
                bucket.append(path)

    for raw in changed_paths:
        p = raw.replace("\\", "/").lstrip("./")
        if p == "include/takx/version.hpp":
            continue
        if p in ("include/takx/takx.h", "src/takx/takx_c.cpp"):
            add(("fuzz_takx_c_decode",), p)
        elif p in ("include/takx/takx_rans_decode.hpp", "src/takx/takx_decode.cpp"):
            add(("fuzz_takx_decode", "fuzz_takxc_decode", "fuzz_takx_c_decode"), p)
        elif p in (
            "include/takx/takx_rans_encode.hpp",
            "include/takx/psycho.hpp",
            "src/takx/takx_encode.cpp",
            "src/takx/takx_psycho.cpp",
        ):
            add(("fuzz_takx_encode", "fuzz_takx_c_decode"), p)
        elif p == "include/takx/simd_primitives.hpp":
            add(
                (
                    "fuzz_takx_encode",
                    "fuzz_takx_decode",
                    "fuzz_takxc_decode",
                    "fuzz_takx_c_decode",
                    "fuzz_tak_decode",
                ),
                p,
            )
        elif p in ("include/takx/byte_reader.hpp", "include/takx/md5.hpp"):
            add(
                (
                    "fuzz_takx_encode",
                    "fuzz_takx_decode",
                    "fuzz_takxc_decode",
                    "fuzz_takx_c_decode",
                    "fuzz_io_containers",
                    "fuzz_tags",
                ),
                p,
            )
        elif p.startswith("include/takx/") or p.startswith("src/takx/"):
            add(
                (
                    "fuzz_takx_encode",
                    "fuzz_takx_decode",
                    "fuzz_takxc_decode",
                    "fuzz_takx_c_decode",
                ),
                p,
            )
        elif p.startswith("include/tak_decoder/") or p.startswith("src/tak_compat/"):
            add(("fuzz_tak_decode",), p)
        elif p == "src/io/tag_readers.cpp":
            add(("fuzz_tags",), p)
        elif p == "src/io/audio_transcoder_internal.hpp":
            add(("fuzz_io_containers", "fuzz_tags"), p)
        elif p.startswith("include/tak_io/") or p.startswith("src/io/"):
            add(("fuzz_io_containers",), p)
        elif p.startswith("tests/fuzz/fuzz_") and p.endswith(".cpp"):
            stem = pathlib.PurePosixPath(p).stem
            if stem in ALL_FUZZ_TARGETS:
                add((stem,), p)
    return reqs


def _find_crash_artifacts(directory: pathlib.Path) -> list[str]:
    if not directory.is_dir():
        return []
    return sorted(
        p.name
        for p in directory.rglob("*")
        if p.is_file() and any(tok in p.name for tok in CRASH_ARTIFACT_TOKENS)
    )


def verify_fuzz_target_logs(
    target: str,
    target_dirs: list[tuple[str, pathlib.Path]],
    label: str,
) -> tuple[bool, str]:
    """Verify downloaded fuzz log directory/directories for a single target."""
    if target == "fuzz_takx_encode":
        if not target_dirs:
            return False, f"{label} has no non-expired 'fuzz-log-fuzz_takx_encode' / 'fuzz-log-fuzz_takx_encode-*' artifact"
        all_logs: list[pathlib.Path] = []
        crash_dirs: list[pathlib.Path] = []
        for sname, sdir in target_dirs:
            bad = _find_crash_artifacts(sdir)
            if bad:
                return False, f"{label} shard '{sname}' contains crash artifact(s): {bad}"
            shard_logs = sorted(sdir.rglob("fuzz-*.log"))
            if not shard_logs:
                return False, f"{label} shard '{sname}' contains no fuzz-*.log files"
            max_shard_sec = -1
            for lp in shard_logs:
                txt = lp.read_text(encoding="utf-8", errors="replace")
                sec_matches = FUZZ_DONE_SEC_RE.findall(txt)
                if not sec_matches:
                    return False, f"{label} shard '{sname}' log {lp.name} missing 'Done <N> runs in <S> second(s)'"
                runs_n, secs_n = int(sec_matches[-1][0]), int(sec_matches[-1][1])
                if runs_n <= 0:
                    return False, f"{label} shard '{sname}' log {lp.name} recorded {runs_n} runs (must be > 0)"
                max_shard_sec = max(max_shard_sec, secs_n)
            if max_shard_sec < MIN_ENCODE_FUZZ_SECONDS:
                return (
                    False,
                    f"{label} shard '{sname}' max worker duration {max_shard_sec}s < {MIN_ENCODE_FUZZ_SECONDS}s",
                )
            all_logs.extend(shard_logs)
            crash_dirs.append(sdir)
        enc_errs, _ = check_encode_fuzz_logs(
            all_logs,
            crash_dirs,
            MIN_ENCODE_MULTIFRAME_PER_PRESET,
            MIN_ENCODE_STEREO_MULTIFRAME_PER_PRESET,
            min_expected_logs=1,
        )
        if enc_errs:
            return False, f"{label} failed encode fuzz stats: {'; '.join(enc_errs)}"
        return True, f"{label} ({len(target_dirs)} shard(s), {len(all_logs)} workers)"

    art_name = f"fuzz-log-{target}"
    if not target_dirs:
        return False, f"{label} has no non-expired artifact '{art_name}'"
    sname, sub = target_dirs[0]
    bad = _find_crash_artifacts(sub)
    if bad:
        return False, f"{label} artifact '{sname}' contains crash artifact(s): {bad}"
    lp = next(sub.rglob("fuzz_run.log"), None)
    if lp is None or not lp.is_file():
        return False, f"{label} artifact '{sname}' missing fuzz_run.log"
    txt = lp.read_text(encoding="utf-8", errors="replace")
    if not FUZZ_DONE_LINE_RE.search(txt):
        return False, f"{label} artifact '{sname}' fuzz_run.log missing libFuzzer DONE line"
    sec_matches = FUZZ_DONE_SEC_RE.findall(txt)
    if not sec_matches:
        return False, f"{label} artifact '{sname}' fuzz_run.log missing 'Done <N> runs in <S> second(s)'"
    runs_n, secs_n = int(sec_matches[-1][0]), int(sec_matches[-1][1])
    if runs_n <= 0:
        return False, f"{label} artifact '{sname}' recorded {runs_n} runs (must be > 0)"
    if secs_n < MIN_FUZZ_SECONDS:
        return False, f"{label} artifact '{sname}' ran {secs_n}s < {MIN_FUZZ_SECONDS}s"
    return True, f"{label} ({runs_n} runs in {secs_n}s)"


def verify_fuzz_logs_dir(
    log_dir: pathlib.Path,
    targets: list[str],
) -> tuple[list[str], list[str]]:
    """Verify release-depth fuzz log artifacts already downloaded under `log_dir`."""
    errors: list[str] = []
    summaries: list[str] = []
    if not log_dir.is_dir():
        return [f"fuzz log directory does not exist: {log_dir}"], summaries

    subdirs = sorted(p for p in log_dir.iterdir() if p.is_dir())
    for target in targets:
        if target not in ALL_FUZZ_TARGETS:
            errors.append(f"unknown fuzz target {target!r}; expected one of {list(ALL_FUZZ_TARGETS)}")
            continue
        if target == "fuzz_takx_encode":
            exact = "fuzz-log-fuzz_takx_encode"
            prefix = "fuzz-log-fuzz_takx_encode-"
            matched = [(p.name, p) for p in subdirs if p.name == exact or p.name.startswith(prefix)]
            if not matched and any(log_dir.glob("fuzz-*.log")):
                matched = [(log_dir.name, log_dir)]
        else:
            art_name = f"fuzz-log-{target}"
            matched = [(p.name, p) for p in subdirs if p.name == art_name]
            if not matched and len(targets) == 1 and (log_dir / "fuzz_run.log").is_file():
                matched = [(log_dir.name, log_dir)]
        ok, msg = verify_fuzz_target_logs(target, matched, target)
        if ok:
            summaries.append(msg)
        else:
            errors.append(msg)
    return errors, summaries


def verify_fuzz_target_on_run(
    target: str,
    repo: str,
    run: RunInfo,
    target_sha: str,
    non_expired_art_names: set[str],
    provider: Provider,
    dest_dir: pathlib.Path,
) -> tuple[bool, str]:
    """Verify a single fuzz target's downloaded log artifacts on one exact-SHA workflow run."""
    if run.head_sha != target_sha:
        return False, f"run {run.run_id} head_sha {run.head_sha[:12]} != TARGET_SHA {target_sha[:12]}"
    if run.status != "completed" or run.conclusion != "success":
        return False, f"run {run.run_id} did not succeed ({run.status}/{run.conclusion})"

    run_dir = dest_dir / f"{target}_{run.run_id}"
    if target == "fuzz_takx_encode":
        exact = "fuzz-log-fuzz_takx_encode"
        prefix = "fuzz-log-fuzz_takx_encode-"
        shard_names = sorted(n for n in non_expired_art_names if n == exact or n.startswith(prefix))
        if not shard_names:
            return False, f"run {run.run_id} has no non-expired '{exact}' / '{prefix}*' artifact"
        target_dirs: list[tuple[str, pathlib.Path]] = []
        for sname in shard_names:
            sdir = run_dir / sname
            if not provider.download_artifact(repo, run.run_id, sname, sdir):
                return False, f"run {run.run_id} failed to download shard artifact '{sname}'"
            target_dirs.append((sname, sdir))
        return verify_fuzz_target_logs(target, target_dirs, f"run {run.run_id}")

    art_name = f"fuzz-log-{target}"
    if art_name not in non_expired_art_names:
        return False, f"run {run.run_id} has no non-expired artifact '{art_name}'"
    sub = run_dir / target
    if not provider.download_artifact(repo, run.run_id, art_name, sub):
        return False, f"run {run.run_id} failed to download artifact '{art_name}'"
    return verify_fuzz_target_logs(target, [(art_name, sub)], f"run {run.run_id}")


def latest_matching_run(runs: list[RunInfo], wf: str, *, require_success: bool) -> RunInfo | None:
    matching = [
        r
        for r in runs
        if r.name == wf
        and (wf != "Public Corpus Benchmark" or r.head_branch in ("main", "master"))
        and (not require_success or (r.status == "completed" and r.conclusion == "success"))
    ]
    matching.sort(key=lambda r: (r.created_at, r.run_id), reverse=True)
    return matching[0] if matching else None


def all_passing_timing_runs(runs: list[RunInfo]) -> list[RunInfo]:
    matching = [
        r
        for r in runs
        if r.name == TIMING_WORKFLOW and r.status == "completed" and r.conclusion == "success"
    ]
    matching.sort(key=lambda r: (r.created_at, r.run_id))
    return matching


_FRESHNESS_EXPLANATION_RE = re.compile(
    r"\b(unchanged from|unchanged since|byte-identical|no codec change|no encoder/decoder change|carry-over)\b",
    re.IGNORECASE,
)


def check_readme_figure_freshness(repo_root: pathlib.Path, current_tag: str, errors: list[str]) -> None:
    """Fail release gate if archived competitor timing figures are older than `current_tag` without explanation."""
    target_sv = parse_semver_tag(current_tag)
    if target_sv is None:
        return
    ver = current_tag[1:] if current_tag.startswith("v") else current_tag
    p1 = repo_root / "docs" / "assets" / "competitor_timing_win64_run1.json"
    p2 = repo_root / "docs" / "assets" / "competitor_timing_win64_run2.json"
    rm_path = repo_root / "README.md"
    if not (p1.is_file() and p2.is_file() and rm_path.is_file()):
        return
    readme_text = rm_path.read_text(encoding="utf-8")
    start_hdr = "### Encode & Decode Speed Ratios"
    end_marker = "<!-- COMPETITOR_TIMING_TABLE_END -->"
    i0 = readme_text.find(start_hdr)
    i1 = readme_text.find(end_marker)
    section = readme_text[i0 : i1 + len(end_marker)] if (i0 >= 0 and i1 > i0) else readme_text
    for idx, p in ((1, p1), (2, p2)):
        try:
            doc = json.loads(p.read_text(encoding="utf-8"))
        except Exception as exc:
            errors.append(f"Invalid JSON in {p.name}: {exc}")
            continue
        takc_s = str((doc.get("tool_versions") or {}).get("takc", ""))
        m = re.search(r"TAKX Audio Codec\s+(\d+\.\d+\.\d+)", takc_s)
        if not m:
            continue
        meas_ver = m.group(1)
        meas_sv = parse_semver_tag(f"v{meas_ver}")
        if meas_sv is not None and meas_sv < target_sv:
            has_ver = meas_ver in section
            has_reason = bool(_FRESHNESS_EXPLANATION_RE.search(section))
            if not (has_ver and has_reason):
                errors.append(
                    f"README.md competitor timing run{idx} figures are from {meas_ver}, older than release {ver}, "
                    f"without naming {meas_ver} and explaining why they still apply"
                )


def check_changelog_dates(
    repo: str,
    current_tag: str,
    changelog_text: str,
    provider: Provider,
    errors: list[str],
    *,
    require_current_dated: bool = True,
) -> None:
    """Enforce CHANGELOG.md section dates match each tag's UTC date.

    Checks dated headings against `provider.tag_utc_date(tag)` both before and after GitHub
    Release publication, falling back to the GitHub Release `published_at` UTC date only when the
    git tag is unavailable locally (or UTC today for unpublished pre-tag checks). When
    `require_current_dated=False` (`--mode cited` during development), `current_tag` must use an
    undated heading `## [ver]` if unpublished, and any date on an unpublished version (current or
    non-current, other than legacy 2.0.0 / 2.2.0) is rejected.
    """
    try:
        published = provider.list_releases(repo)
    except Exception as exc:
        errors.append(f"Failed to query GitHub Releases for changelog date check: {exc}")
        return
    today = provider.utc_today()
    cur_ver = current_tag[1:] if current_tag.startswith("v") else current_tag
    cur_tag_date = provider.tag_utc_date(current_tag) if require_current_dated else None
    found_current = False
    for m in CHANGELOG_HEADING_DATE_RE.finditer(changelog_text):
        ver, cl_date = m.group(1), m.group(2)
        tag = f"v{ver}"
        if tag in published:
            tag_date = provider.tag_utc_date(tag)
            expected_date = tag_date if tag_date is not None else published[tag]
            if cl_date != expected_date:
                src_label = (
                    f"tag {tag} UTC date is {tag_date}"
                    if tag_date is not None
                    else f"GitHub Release {tag} published_at UTC date is {published[tag]}"
                )
                errors.append(
                    f"CHANGELOG.md date mismatch for [{ver}]: changelog has {cl_date}, {src_label}"
                )
        elif ver == cur_ver:
            if not require_current_dated:
                errors.append(
                    f"CHANGELOG.md has a date '{cl_date}' on unpublished current version [{ver}] "
                    f"(no GitHub Release {tag})"
                )
            elif cur_tag_date is not None:
                if cl_date != cur_tag_date:
                    errors.append(
                        f"CHANGELOG.md date mismatch for unpublished current release [{ver}]: "
                        f"changelog has {cl_date}, tag {current_tag} UTC date is {cur_tag_date}"
                    )
            elif cl_date != today:
                errors.append(
                    f"CHANGELOG.md date mismatch for unpublished current release [{ver}]: "
                    f"changelog has {cl_date}, expected UTC today {today}"
                )
        elif ver in LEGACY_UNPUBLISHED_DATED_VERSIONS:
            pass
        else:
            errors.append(
                f"CHANGELOG.md has a date '{cl_date}' on unpublished version [{ver}] "
                f"(no GitHub Release {tag})"
            )
        if ver == cur_ver:
            found_current = True
    if not found_current:
        if require_current_dated:
            errors.append(f"CHANGELOG.md has no dated heading '## [{cur_ver}] - YYYY-MM-DD'")
        elif not re.search(rf"^## \[{re.escape(cur_ver)}\]\s*$", changelog_text, re.MULTILINE):
            errors.append(
                f"CHANGELOG.md has no heading '## [{cur_ver}]' or '## [{cur_ver}] - YYYY-MM-DD'"
            )


def extract_changelog_section(changelog_text: str, version: str) -> str:
    m = re.search(
        rf"^## \[{re.escape(version)}\][^\n]*\n(.*?)(?=^## \[|\Z)",
        changelog_text,
        re.MULTILINE | re.DOTALL,
    )
    return m.group(1).strip() if m else ""


def check_text_encoding(label: str, text: str, errors: list[str]) -> None:
    for lineno, line in enumerate(text.splitlines(), start=1):
        for ch in line:
            o = ord(ch)
            if (o < 32 and ch not in ("\t", "\r")) or o == 127:
                errors.append(f"{label}:{lineno}: contains control character U+{o:04X}")
                break
        for tok in MOJIBAKE_TOKENS:
            if tok in line:
                errors.append(f"{label}:{lineno}: contains likely mis-encoded text {tok!r}")
                break


def _narrow_clause(line: str, st: int, en: int) -> str:
    left = max(line.rfind(";", 0, st), line.rfind(". ", 0, st), line.rfind("|", 0, st))
    left = 0 if left < 0 else left + 1
    cands = [x for x in (line.find(";", en), line.find(". ", en), line.find("|", en)) if x >= 0]
    right = min(cands) if cands else len(line)
    return line[left:right].strip()


def _enclosing_paren_info(line: str, st: int) -> tuple[int, int] | None:
    """Return (open_pos, close_pos) of the innermost '(' enclosing `st`, or None at top level."""
    depth = 0
    open_pos = -1
    for i in range(st - 1, -1, -1):
        ch = line[i]
        if ch == ")":
            depth += 1
        elif ch == "(":
            if depth == 0:
                open_pos = i
                break
            depth -= 1
    if open_pos < 0:
        return None
    depth = 0
    close_pos = len(line)
    for i in range(open_pos + 1, len(line)):
        ch = line[i]
        if ch == "(":
            depth += 1
        elif ch == ")":
            if depth == 0:
                close_pos = i
                break
            depth -= 1
    return open_pos, close_pos


def _narrow_clause_and_prefix(line: str, st: int, en: int) -> tuple[str, str]:
    pinfo = _enclosing_paren_info(line, st)
    if pinfo is None:
        return _narrow_clause(line, st, en), ""
    open_pos, close_pos = pinfo
    left = max(line.rfind(";", 0, st), line.rfind(". ", 0, st), line.rfind("|", 0, st))
    left = 0 if left < 0 else left + 1
    left = max(left, open_pos + 1)
    cands = [x for x in (line.find(";", en), line.find(". ", en), line.find("|", en)) if x >= 0]
    right = min(cands) if cands else len(line)
    right = min(right, close_pos)
    clause = line[left:right].strip()
    # Extract top-level introducing phrase strictly before the enclosing '('.
    depth = 0
    prefix_start = 0
    for i in range(open_pos - 1, -1, -1):
        ch = line[i]
        if ch == ")":
            depth += 1
        elif ch == "(":
            if depth > 0:
                depth -= 1
        elif depth == 0:
            if ch in (";", "|"):
                prefix_start = i + 1
                break
            if ch == "." and i + 1 < open_pos and line[i + 1] == " ":
                prefix_start = i + 2
                break
    parent_prefix = line[prefix_start:open_pos].strip()
    return clause, parent_prefix


def _is_ignored_bare_token(line: str, st: int, en: int, rid: int) -> bool:
    if rid < 1_000_000_000 or rid >= 100_000_000_000:
        return True
    prefix = line[max(0, st - 20) : st]
    # Skip job URLs, job labels, Dependabot `Update #<id>`, and timestamp/file offsets.
    if re.search(r"(/jobs?/|jobs?\s+[`]?|Update\s+#|sha256:)\s*$", prefix, re.IGNORECASE):
        return True
    # Skip URL path segments that are not actions/runs (e.g. /check-runs/<id>).
    if re.search(r"check-runs/$", prefix):
        return True
    # Skip if part of a slash-separated actions/runs/ URL (already captured by RUN_URL_RE).
    if prefix.endswith("actions/runs/"):
        return True
    # Skip ISO/RFC timestamps or decimal fractions like 1.2345678901.
    if st > 0 and line[st - 1] == "." and st >= 2 and line[st - 2].isdigit():
        return True
    return False


def _row_or_heading_context(line: str, current_heading: str) -> str:
    s = line.strip()
    if s.startswith("|") and s.count("|") >= 3:
        # Markdown table row: include the first two columns (date + commit, or branch + head commit)
        # plus the heading if needed.
        parts = [p.strip() for p in s.strip("|").split("|")]
        if len(parts) >= 2:
            return f"{parts[0]} | {parts[1]}"
    return current_heading


def extract_run_citations(
    text: str, *, source_name: str, include_bare: bool
) -> list[Citation]:
    """Return list of `Citation`s for run URLs and (when `include_bare`) bare run IDs."""
    out: list[Citation] = []
    seen: set[tuple[int, int]] = set()
    current_heading = ""
    if source_name.endswith(".json"):
        try:
            doc = json.loads(text)
            if isinstance(doc, dict):
                for key in ("commit", "head_sha"):
                    val = doc.get(key)
                    if isinstance(val, str) and re.fullmatch(r"[0-9a-f]{7,40}", val):
                        current_heading = f"commit {val}"
                        break
        except Exception:
            pass
    for lineno, line in enumerate(text.splitlines(), start=1):
        hm = HEADING_RE.match(line.strip())
        if hm:
            current_heading = hm.group(1).strip()

        # Mask hex digests (>= 16 hex chars) to avoid matching 10-digit runs inside SHA-256s.
        masked = re.sub(r"\b[0-9a-f]{16,}\b", lambda m: "x" * len(m.group(0)), line)
        row_ctx = _row_or_heading_context(line, current_heading)

        matches: list[tuple[int, int, int, bool]] = []
        for m in RUN_URL_RE.finditer(line):
            matches.append((m.start(), m.end(), int(m.group(1)), m.group(3) is not None))
        if include_bare:
            for m in BARE_RUN_WORD_RE.finditer(masked):
                rid = int(m.group(1))
                if not _is_ignored_bare_token(line, m.start(1), m.end(1), rid):
                    matches.append((m.start(1), m.end(1), rid, False))
            for m in BARE_ID_RE.finditer(masked):
                rid = int(m.group(1))
                if not _is_ignored_bare_token(line, m.start(1), m.end(1), rid):
                    matches.append((m.start(1), m.end(1), rid, False))

        # Prefer URL matches first so attempt URLs retain is_attempt_url=True.
        matches.sort(key=lambda t: (t[0], not t[3]))
        for st, en, rid, is_att in matches:
            if (lineno, rid) in seen:
                continue
            seen.add((lineno, rid))
            clause, parent_prefix = _narrow_clause_and_prefix(line, st, en)
            # In a ledger row (`| date | commit | runs | jobs | notes |`), also expose the row's
            # full line via `row_or_heading` for failure-label checks without leaking unrelated SHAs.
            out.append(Citation(rid, f"{source_name}:{lineno}", clause, row_ctx, is_att, parent_prefix))
    return out


def infer_expected_refs(
    text: str, current_tag: str, provider: Provider
) -> list[str]:
    """Find explicit commit SHAs or version tags in `text` (ignoring 64-char SHA-256 hashes)."""
    refs: list[str] = []
    cleaned = re.sub(r"\b[0-9a-f]{41,}\b", "", text)
    cleaned = re.sub(r"actions/runs/\d+(?:/attempts/\d+)?(?:/job/\d+)?", "", cleaned)
    cleaned = re.sub(r"\b\d{9,}\b", "", cleaned)
    for m in HEX_SHA_RE.finditer(cleaned):
        tok = m.group(1)
        if provider.is_valid_commit_ref(tok) and tok not in refs:
            refs.append(tok)
    for m in TAG_REF_RE.finditer(cleaned):
        tag = m.group(1)
        if tag != current_tag and provider.is_valid_commit_ref(tag) and tag not in refs:
            refs.append(tag)
    return refs


def _has_failure_label(clause: str, full_line: str) -> bool:
    for txt in (clause, full_line):
        if FAILURE_LABEL_RE.search(txt):
            return True
    # Also check Markdown ledger `Jobs Passed / Total` column for k/n with k < n.
    s = full_line.strip()
    if s.startswith("|") and s.count("|") >= 4:
        parts = [p.strip() for p in s.strip("|").split("|")]
        if len(parts) >= 4:
            for m in JOB_RATIO_RE.finditer(parts[3]):
                k, n = int(m.group(1)), int(m.group(2))
                if k < n or (k == 0 and n == 0):
                    return True
    return False


def verify_cited_runs(
    repo: str,
    target_sha: str,
    current_tag: str,
    current_release_run_id: int | None,
    sources: list[tuple[str, str, bool, bool]],
    provider: Provider,
    errors: list[str],
    *,
    allow_in_progress_ledger: bool = False,
) -> int:
    """Verify every cited run across `sources` = `(name, text, include_bare, allow_labeled_failures)`."""
    target_tree = provider.tree_for_ref(target_sha)
    if target_tree is None:
        errors.append(f"Cannot resolve git tree for TARGET_SHA {target_sha}")
        return 0

    provider.preload_runs(repo)
    checked = 0
    for src_name, text, include_bare, allow_labeled_failures in sources:
        lines = text.splitlines()
        for cit in extract_run_citations(text, source_name=src_name, include_bare=include_bare):
            rid = cit.run_id
            if current_release_run_id is not None and rid == current_release_run_id:
                continue  # The in-progress Release workflow publishing this very release.
            checked += 1
            info = provider.get_run(repo, rid)
            if info is None:
                errors.append(f"{cit.source_label}: cited run {rid} could not be fetched from GitHub API")
                continue

            lineno = int(cit.source_label.rsplit(":", 1)[1])
            full_line = lines[lineno - 1] if 1 <= lineno <= len(lines) else cit.clause

            if info.status != "completed" or info.conclusion != "success":
                if allow_in_progress_ledger and allow_labeled_failures and info.status in ("queued", "in_progress"):
                    pass
                elif allow_labeled_failures and (cit.is_attempt_url or _has_failure_label(cit.clause, full_line)):
                    pass
                else:
                    errors.append(
                        f"{cit.source_label}: cited run {rid} ({info.name}) did not succeed "
                        f"(status={info.status}, conclusion={info.conclusion})"
                    )
                    continue

            run_tree = provider.tree_for_ref(info.head_sha)
            if run_tree is None:
                errors.append(
                    f"{cit.source_label}: cited run {rid} head_sha {info.head_sha} has no resolvable git tree"
                )
                continue

            explicit_refs = infer_expected_refs(cit.clause, current_tag, provider)
            if not explicit_refs and cit.parent_prefix:
                explicit_refs = infer_expected_refs(cit.parent_prefix, current_tag, provider)
            if not explicit_refs and cit.row_or_heading:
                explicit_refs = infer_expected_refs(cit.row_or_heading, current_tag, provider)
            if explicit_refs:
                matched = any(provider.tree_for_ref(ref) == run_tree for ref in explicit_refs)
                if not matched:
                    # Also allow matching the enclosing row/heading refs when a clause mentions a second
                    # commit (e.g. a diff against v2.6.0 in a row whose Commit column is the run's SHA).
                    extra_refs = infer_expected_refs(cit.row_or_heading, current_tag, provider) if cit.row_or_heading else []
                    all_refs = explicit_refs + [r for r in extra_refs if r not in explicit_refs]
                    if not any(provider.tree_for_ref(ref) == run_tree for ref in all_refs):
                        errors.append(
                            f"{cit.source_label}: cited run {rid} ran on {info.head_sha[:12]} "
                            f"(tree {run_tree[:12]}), which matches none of the refs {all_refs} named beside it"
                        )
            else:
                if run_tree != target_tree:
                    errors.append(
                        f"{cit.source_label}: cited run {rid} ran on {info.head_sha[:12]} "
                        f"(tree {run_tree[:12]}), expected TARGET_SHA {target_sha[:12]} "
                        f"(tree {target_tree[:12]}) — cite the exact commit SHA beside historical runs"
                    )
    return checked


def default_doc_sources(repo_root: pathlib.Path, *, include_ledger: bool = True) -> list[tuple[str, str, bool, bool]]:
    sources: list[tuple[str, str, bool, bool]] = []
    cl_path = repo_root / "CHANGELOG.md"
    if cl_path.is_file():
        sources.append(("CHANGELOG.md", cl_path.read_text(encoding="utf-8"), True, False))
    rm_path = repo_root / "README.md"
    if rm_path.is_file():
        sources.append(("README.md", rm_path.read_text(encoding="utf-8"), True, False))
    cmake_path = repo_root / "CMakeLists.txt"
    if cmake_path.is_file():
        sources.append(("CMakeLists.txt", cmake_path.read_text(encoding="utf-8"), True, False))
    wf_dir = repo_root / ".github" / "workflows"
    if wf_dir.is_dir():
        for p in sorted(wf_dir.glob("*.yml")):
            if p.is_file():
                sources.append((p.relative_to(repo_root).as_posix(), p.read_text(encoding="utf-8"), True, False))
    assets_dir = repo_root / "docs" / "assets"
    if assets_dir.is_dir():
        for p in sorted(assets_dir.glob("*.json")):
            if p.is_file():
                sources.append((p.relative_to(repo_root).as_posix(), p.read_text(encoding="utf-8"), True, False))
    tools_dir = repo_root / "tools"
    if tools_dir.is_dir():
        for p in sorted(tools_dir.glob("public_corpus*.json")):
            if p.is_file():
                sources.append((p.relative_to(repo_root).as_posix(), p.read_text(encoding="utf-8"), True, False))
    if include_ledger:
        vm_path = repo_root / "docs" / "VERIFICATION.md"
        if vm_path.is_file():
            sources.append(("docs/VERIFICATION.md", vm_path.read_text(encoding="utf-8"), True, True))
    return sources


def parse_semver_tag(tag: str) -> tuple[int, int, int] | None:
    m = re.match(r"^v(\d+)\.(\d+)\.(\d+)$", tag.strip())
    if not m:
        return None
    return (int(m.group(1)), int(m.group(2)), int(m.group(3)))


def discover_published_tags(repo: str, provider: Provider, min_tag: str, errors: list[str]) -> list[str]:
    """Return sorted published GitHub Release tags with semver >= `min_tag`."""
    min_ver = parse_semver_tag(min_tag)
    if min_ver is None:
        errors.append(f"Invalid --min-published-tag value: {min_tag!r} (expected vX.Y.Z)")
        return []
    try:
        published = provider.list_releases(repo)
    except Exception as exc:
        errors.append(f"Failed to list GitHub Releases for dynamic published-notes discovery: {exc}")
        return []
    matched: list[tuple[tuple[int, int, int], str]] = []
    for tag in published:
        sv = parse_semver_tag(tag)
        if sv is not None and sv >= min_ver:
            matched.append((sv, tag))
    matched.sort(key=lambda item: item[0])
    tags = [tag for _, tag in matched]
    if not tags:
        errors.append(f"No published GitHub Releases found >= {min_tag} in {repo}")
    return tags


def verify_published_release_notes(
    repo: str,
    tags: list[str],
    provider: Provider,
    errors: list[str],
    *,
    notes_file: pathlib.Path | None = None,
) -> int:
    """Verify encoding, hosted-runner time lint, and cited runs in published GitHub Release notes."""
    if notes_file is not None and len(tags) != 1:
        errors.append("--notes-file requires exactly one --published-tag")
        return 0
    checked = 0
    for tag in tags:
        if notes_file is not None:
            body: str | None = notes_file.read_text(encoding="utf-8")
        else:
            body = provider.get_release_body(repo, tag)
        if body is None or not body.strip():
            errors.append(f"Published GitHub Release {tag!r} not found or has empty notes")
            continue
        label = f"release:{tag}"
        check_text_encoding(label, body, errors)
        check_hosted_runner_times_text(label, body, errors)
        checked += verify_cited_runs(
            repo=repo,
            target_sha=tag,
            current_tag=tag,
            current_release_run_id=None,
            sources=[(label, body, True, False)],
            provider=provider,
            errors=errors,
        )
    return checked


def check_fuzz_gate(
    repo: str,
    target_sha: str,
    tag: str,
    provider: Provider,
    runs: list[RunInfo],
    errors: list[str],
    *,
    work_dir: pathlib.Path | None = None,
) -> list[str]:
    prev_tag = provider.previous_release_tag(tag)
    verified: list[str] = []
    if prev_tag is None:
        return verified
    try:
        changed_paths = provider.changed_files_between(prev_tag, target_sha)
    except Exception as exc:
        errors.append(f"Failed to diff {prev_tag}..{target_sha[:12]} for fuzz gate: {exc}")
        return verified
    req_fuzz = required_fuzz_targets_for_paths(changed_paths)
    if not req_fuzz:
        return verified

    fuzz_runs = sorted(
        [
            r
            for r in runs
            if r.name == FUZZ_WORKFLOW
            and r.status == "completed"
            and r.conclusion == "success"
            and r.head_sha == target_sha
        ],
        key=lambda r: (r.created_at, r.run_id),
        reverse=True,
    )
    art_names_by_run: dict[int, set[str]] = {}
    for fr in fuzz_runs:
        art_names_by_run[fr.run_id] = {
            str(a.get("name", ""))
            for a in provider.list_artifacts(repo, fr.run_id)
            if not a.get("expired", False) and str(a.get("name", ""))
        }
    tmp_ctx = None
    fuzz_dest = work_dir / "fuzz_gate" if work_dir is not None else None
    if fuzz_dest is None:
        tmp_ctx = tempfile.TemporaryDirectory(prefix="takx_fuzz_gate_")
        fuzz_dest = pathlib.Path(tmp_ctx.name)
    try:
        for ft, matched_files in sorted(req_fuzz.items()):
            sample = ", ".join(matched_files[:5])
            if len(matched_files) > 5:
                sample += f", ... (+{len(matched_files) - 5} more)"
            ok = False
            reasons: list[str] = []
            for fr in fuzz_runs:
                names = art_names_by_run[fr.run_id]
                if ft == "fuzz_takx_encode":
                    has_cand = any(
                        n == "fuzz-log-fuzz_takx_encode" or n.startswith("fuzz-log-fuzz_takx_encode-")
                        for n in names
                    )
                else:
                    has_cand = f"fuzz-log-{ft}" in names
                if not has_cand:
                    continue
                passed_ft, reason = verify_fuzz_target_on_run(
                    ft, repo, fr, target_sha, names, provider, fuzz_dest
                )
                if passed_ft:
                    ok = True
                    verified.append(ft)
                    break
                reasons.append(reason)
            if not ok:
                detail = "; ".join(reasons) if reasons else (
                    f"no passing '{FUZZ_WORKFLOW}' run with exact head_sha {target_sha[:12]} "
                    f"has non-expired log artifact for '{ft}'"
                )
                errors.append(
                    f"Release {tag} changes code covered by '{ft}' since {prev_tag} ({sample}), "
                    f"but fuzz gate failed: {detail}"
                )
    finally:
        if tmp_ctx is not None:
            tmp_ctx.cleanup()
    return verified


def check_gate(
    repo: str,
    target_sha: str,
    tag: str,
    repo_root: pathlib.Path,
    provider: Provider,
    errors: list[str],
    *,
    work_dir: pathlib.Path | None = None,
) -> tuple[RunInfo | None, RunInfo | None, list[RunInfo]]:
    runs = provider.list_runs_for_sha(repo, target_sha)
    target_tree = provider.tree_for_ref(target_sha)
    recent_runs = provider.list_recent_runs(repo)
    seen_ids = {r.run_id for r in runs}
    all_runs = list(runs) + [r for r in recent_runs if r.run_id not in seen_ids]
    cov_run: RunInfo | None = None
    timing_run: RunInfo | None = None
    passed_runs: list[RunInfo] = []

    def _matches_target_tree(r: RunInfo) -> bool:
        if r.head_sha == target_sha:
            return True
        if target_tree is None:
            return False
        return provider.tree_for_ref(r.head_sha) == target_tree

    def _is_full_passing(wf_name: str, r: RunInfo) -> tuple[bool, str, list[dict]]:
        if r.status != "completed" or r.conclusion != "success":
            return False, f"{r.status}/{r.conclusion}", []
        arts = provider.list_artifacts(repo, r.run_id) if wf_name == "Build & Test" else []
        jobs = provider.list_jobs(repo, r.run_id)
        ok, reason = is_full_workflow_run(wf_name, jobs, arts if wf_name == "Build & Test" else None)
        return ok, reason, arts

    for wf in REQUIRED_PUSH_WORKFLOWS:
        # Prefer exact target_sha (and main/master for Public Corpus Benchmark), then any same-tree full run.
        cands = [r for r in all_runs if r.name == wf and _matches_target_tree(r)]
        cands.sort(
            key=lambda r: (
                r.head_sha == target_sha,
                r.head_branch in ("main", "master"),
                r.created_at,
                r.run_id,
            ),
            reverse=True,
        )
        matched_run: RunInfo | None = None
        last_reason = "missing"
        for cand in cands:
            ok, reason, _ = _is_full_passing(wf, cand)
            if ok:
                matched_run = cand
                break
            last_reason = f"run {cand.run_id} on {cand.head_sha[:12]}: {reason}"
        if matched_run is None:
            errors.append(
                f"Required push workflow '{wf}' on {target_sha[:12]} (or same tree) has no full passing run ({last_reason})"
            )
        else:
            passed_runs.append(matched_run)
            if wf == "Build & Test":
                cov_run = matched_run

    timing_runs = all_passing_timing_runs(runs)
    if not timing_runs:
        errors.append(f"Required workflow '{TIMING_WORKFLOW}' has no passing run on {target_sha[:12]}")
    else:
        passed_runs.extend(timing_runs)
        timing_run = timing_runs[-1]

    if cov_run is not None:
        arts = provider.list_artifacts(repo, cov_run.run_id)
        if not any(a.get("name") == COV_ARTIFACT and not a.get("expired", False) for a in arts):
            errors.append(f"Missing non-expired '{COV_ARTIFACT}' artifact on Build & Test run {cov_run.run_id}")

    for tr in timing_runs:
        arts = provider.list_artifacts(repo, tr.run_id)
        if not any(a.get("name") == TIMING_ARTIFACT and not a.get("expired", False) for a in arts):
            errors.append(
                f"Missing non-expired '{TIMING_ARTIFACT}' artifact on Public Corpus Timing Ratio run {tr.run_id}"
            )

    check_fuzz_gate(repo, target_sha, tag, provider, runs, errors, work_dir=work_dir)

    ver = tag[1:] if tag.startswith("v") else tag
    changelog = (repo_root / "CHANGELOG.md").read_text(encoding="utf-8")
    sec = extract_changelog_section(changelog, ver)
    if not sec:
        errors.append(f"CHANGELOG.md has no non-empty '## [{ver}]' section")
    check_changelog_dates(repo, tag, changelog, provider, errors)
    check_readme_figure_freshness(repo_root, tag, errors)

    verify_cited_runs(
        repo=repo,
        target_sha=target_sha,
        current_tag=tag,
        current_release_run_id=None,
        sources=default_doc_sources(repo_root, include_ledger=True),
        provider=provider,
        errors=errors,
    )
    return cov_run, timing_run, passed_runs


def compare_coverage(totals: dict, prev_tag: str, prev_body: str | None, changelog_section: str, errors: list[str]) -> str:
    """Return the change against the last release; every fall must be named in this version's changelog section."""
    found = PUBLISHED_COVERAGE_RE.search(prev_body or "")
    if not found:
        errors.append(f"The published notes of {prev_tag} give no coverage to compare with")
        return ""
    blocks = [b.lower() for b in re.split(r"\n\s*\n|\n(?=\s*[-*] )", changelog_section)]
    changes: list[str] = []
    for part, before_s in zip(COVERAGE_PARTS, found.groups()):
        now_s = f"{totals[part]['percent']:.2f}"
        changes.append(f"{part} `{float(now_s) - float(before_s):+.2f}`")
        if float(now_s) < float(before_s) and not any("coverage" in b and part in b and f"{before_s}%" in b for b in blocks):
            errors.append(
                f"Coverage of {part} fell from {before_s}% ({prev_tag}) to {now_s}%, and the changelog does not say so: "
                f"name 'coverage', '{part}' and '{before_s}%' in one entry"
            )
    return f" Against `{prev_tag}`, in percentage points: {', '.join(changes)}."


def generate_notes(
    repo: str,
    target_sha: str,
    tag: str,
    release_run_url: str,
    release_run_id: int | None,
    repo_root: pathlib.Path,
    provider: Provider,
    work_dir: pathlib.Path,
) -> tuple[str | None, list[str]]:
    errors: list[str] = []
    cov_run, timing_run, passed_runs = check_gate(repo, target_sha, tag, repo_root, provider, errors, work_dir=work_dir)
    if errors or cov_run is None or timing_run is None:
        return None, errors

    cov_dir = work_dir / "cov"
    if not provider.download_artifact(repo, cov_run.run_id, COV_ARTIFACT, cov_dir):
        errors.append(f"Failed to download '{COV_ARTIFACT}' from Build & Test run {cov_run.run_id}")
        return None, errors
    cov_json = next(cov_dir.rglob("coverage_summary.json"), None)
    if cov_json is None or not cov_json.is_file():
        errors.append(f"Artifact '{COV_ARTIFACT}' from run {cov_run.run_id} is missing coverage_summary.json")
        return None, errors
    try:
        tots = json.loads(cov_json.read_text(encoding="utf-8"))["data"][0]["totals"]
        cov_line = (
            f"**Tagged-Commit Coverage (`Build & Test` run [`{cov_run.run_id}`]({cov_run.html_url}) "
            f"on `{cov_run.head_sha[:7]}`, Linux Clang `llvm-cov`):** "
            f"lines `{tots['lines']['percent']:.2f}%` (`{tots['lines']['covered']:,}/{tots['lines']['count']:,}`), "
            f"functions `{tots['functions']['percent']:.2f}%` (`{tots['functions']['covered']:,}/{tots['functions']['count']:,}`), "
            f"regions `{tots['regions']['percent']:.2f}%` (`{tots['regions']['covered']:,}/{tots['regions']['count']:,}`), "
            f"branches `{tots['branches']['percent']:.2f}%` (`{tots['branches']['covered']:,}/{tots['branches']['count']:,}`)."
        )
        prev_tag = provider.previous_release_tag(tag)
        if prev_tag is not None:
            section = extract_changelog_section((repo_root / "CHANGELOG.md").read_text(encoding="utf-8"), tag.removeprefix("v"))
            cov_line += compare_coverage(tots, prev_tag, provider.get_release_body(repo, prev_tag), section, errors)
            if errors:
                return None, errors
    except Exception as exc:
        errors.append(f"Invalid coverage_summary.json from run {cov_run.run_id}: {exc}")
        return None, errors

    all_sha_runs = provider.list_runs_for_sha(repo, target_sha)
    timing_runs = all_passing_timing_runs(all_sha_runs) or [timing_run]
    timing_blocks: list[str] = []
    for tr in timing_runs:
        t_dir = work_dir / f"timing_{tr.run_id}"
        if not provider.download_artifact(repo, tr.run_id, TIMING_ARTIFACT, t_dir):
            errors.append(f"Failed to download '{TIMING_ARTIFACT}' from timing run {tr.run_id}")
            return None, errors
        t_json = next(t_dir.rglob("timing_ratios.json"), None)
        if t_json is None or not t_json.is_file():
            errors.append(f"Artifact '{TIMING_ARTIFACT}' from run {tr.run_id} is missing timing_ratios.json")
            return None, errors
        try:
            td = json.loads(t_json.read_text(encoding="utf-8"))
            presets = td.get("presets") or []
            if not presets:
                raise ValueError("presets array is empty")
            cpu_model = str(td.get("cpu_model", "")).strip()
            if not cpu_model:
                raise ValueError("missing non-empty cpu_model")
            bl = td.get("baseline", {}).get("label", "baseline")
            n_runs = td.get("methodology", {}).get("runs", 5)
            rows = [
                f"**Tagged-Commit Timing Ratios (`Public Corpus Timing Ratio` run [`{tr.run_id}`]({tr.html_url}) "
                f"on `{tr.head_sha[:7]}`, CPU: `{cpu_model}`, Corpus v1, AB/BA median of {n_runs}, `>1.00x` = faster than `{bl}`):**\n",
                "| Preset | Baseline (B) | Candidate (B) | Delta (B) | Encode Ratio | Decode Ratio |",
                "| :--- | ---: | ---: | ---: | ---: | ---: |",
            ]
            for p in presets:
                db = int(p["delta_bytes"])
                db_s = "0" if db == 0 else f"{db:+,}"
                rows.append(
                    f"| `-{p['preset']}` | `{int(p['baseline_bytes']):,}` | `{int(p['candidate_bytes']):,}` | "
                    f"`{db_s}` | `{float(p['encode_ratio']):.2f}x` | `{float(p['decode_ratio']):.2f}x` |"
                )
            timing_blocks.append("\n".join(rows))
        except Exception as exc:
            errors.append(f"Invalid timing_ratios.json from run {tr.run_id}: {exc}")
            return None, errors
    timing_block = "\n\n".join(timing_blocks)

    # Optional: summarize any passing Scheduled libFuzzer Fuzzing runs on the exact tagged commit.
    fuzz_lines: list[str] = []
    fuzz_runs = sorted(
        [
            r
            for r in all_sha_runs
            if r.name == "Scheduled libFuzzer Fuzzing"
            and r.status == "completed"
            and r.conclusion == "success"
            and r.head_sha == target_sha
        ],
        key=lambda r: (r.created_at, r.run_id),
    )
    for fr in fuzz_runs:
        f_arts = [a.get("name", "") for a in provider.list_artifacts(repo, fr.run_id) if not a.get("expired", False)]
        enc_arts = sorted(n for n in f_arts if n.startswith("fuzz-log-fuzz_takx_encode"))
        other_arts = sorted(n for n in f_arts if n.startswith("fuzz-log-") and not n.startswith("fuzz-log-fuzz_takx_encode"))
        f_dir = work_dir / f"fuzz_{fr.run_id}"
        parts_desc: list[str] = []
        if enc_arts:
            enc_dir = f_dir / "encode"
            enc_dir.mkdir(parents=True, exist_ok=True)
            for an in enc_arts:
                sub = enc_dir / an
                provider.download_artifact(repo, fr.run_id, an, sub)
            presets_order = ("p0", "p1", "p2", "p3", "p4", "p4m")
            sum_mf = {p: 0 for p in presets_order}
            sum_tot = {p: 0 for p in presets_order}
            sum_st = {p: 0 for p in presets_order}
            grand = 0
            n_logs = 0
            max_rss = 0
            for lp in sorted(enc_dir.rglob("fuzz-*.log")):
                txt = lp.read_text(encoding="utf-8", errors="replace")
                mf_m = re.search(r"FUZZ_TAKX_ENCODE_MULTIFRAME_SUMMARY\s+total_inputs=(\d+)(.*)", txt)
                ch_m = re.search(r"FUZZ_TAKX_ENCODE_CHANNELS_SUMMARY(.*)", txt)
                if not mf_m:
                    continue
                n_logs += 1
                grand += int(mf_m.group(1))
                for k, a_s, b_s in re.findall(r"\b(p[0-4]m?)=(\d+)/(\d+)", mf_m.group(2)):
                    sum_mf[k] += int(a_s)
                    sum_tot[k] += int(b_s)
                if ch_m:
                    for k, csv_s in re.findall(r"\b(p[0-4]m?)=([0-9,]+)", ch_m.group(1)):
                        vals = [int(x) for x in csv_s.split(",")]
                        sum_st[k] += sum(vals[1:])
                for rm in re.findall(r"stat::peak_rss_mb:\s*(\d+)", txt):
                    max_rss = max(max_rss, int(rm))
            if n_logs > 0:
                mf_s = ", ".join(f"{p}={sum_mf[p]}/{sum_tot[p]}" for p in presets_order)
                st_s = ", ".join(f"{p}={sum_st[p]}/{sum_mf[p]}" for p in presets_order)
                parts_desc.append(
                    f"`fuzz_takx_encode` ({len(enc_arts)} shard(s), {n_logs} workers, `{grand:,}` inputs, "
                    f"peak RSS `{max_rss} MB`, `0` crashes; multi-frame: {mf_s}; `>=2`-ch multi-frame: {st_s})"
                )
        for an in other_arts:
            tname = an[len("fuzz-log-"):]
            sub = f_dir / tname
            if provider.download_artifact(repo, fr.run_id, an, sub):
                lp = next(sub.rglob("fuzz_run.log"), None)
                if lp and lp.is_file():
                    txt = lp.read_text(encoding="utf-8", errors="replace")
                    dm = re.search(r"#(\d+)\s+DONE\s+cov:\s*(\d+)\s+ft:\s*(\d+)\s+corp:\s*([^\s]+)(?:.*?exec/s:\s*(\d+))?(?:.*?rss:\s*(\S+))?", txt)
                    if dm:
                        parts_desc.append(
                            f"`{tname}` (`{int(dm.group(1)):,}` runs, `cov: {dm.group(2)}`, `ft: {dm.group(3)}`, "
                            f"`corp: {dm.group(4)}`, `rss: {dm.group(6) or '?'}`, `0` crashes)"
                        )
        if parts_desc:
            fuzz_lines.append(f"- [`{fr.run_id}`]({fr.html_url}) (`{fr.head_sha[:7]}`): " + "; ".join(parts_desc))

    ver = tag[1:] if tag.startswith("v") else tag
    body = extract_changelog_section((repo_root / "CHANGELOG.md").read_text(encoding="utf-8"), ver)
    ci_lines = [f"- **{r.name}**: {r.html_url}" for r in passed_runs]
    body += f"\n\n---\n\n### Verified CI Runs (`{target_sha[:7]}`)\n\n" + "\n".join(ci_lines)
    body += f"\n- **Release**: {release_run_url}"
    body += "\n\n" + cov_line
    body += "\n\n" + timing_block
    if fuzz_lines:
        body += f"\n\n### Tagged-Commit Fuzzing Runs (`{target_sha[:7]}`)\n\n" + "\n".join(fuzz_lines)
    body += (
        "\n\n**LGPL-2.1 §6 source notice**: Complete corresponding source code and build instructions "
        f"for the statically linked `takc` binary are published in this repository at tag `{tag}` "
        "(see `NOTICE` and `LICENSE-LGPL-2.1`).\n"
    )

    check_text_encoding("RELEASE_NOTES.md", body, errors)
    check_hosted_runner_times_text("RELEASE_NOTES.md", body, errors)
    verify_cited_runs(
        repo=repo,
        target_sha=target_sha,
        current_tag=tag,
        current_release_run_id=release_run_id,
        sources=[("RELEASE_NOTES.md", body, True, False)] + default_doc_sources(repo_root, include_ledger=True),
        provider=provider,
        errors=errors,
    )
    if errors:
        return None, errors
    return body, []


def run_self_test() -> int:
    """Prove every missing-figure, failed-run (URL and bare ID), ledger, and encoding condition fails."""
    sha = "aaaa111122223333444455556666777788889999"
    old_sha = "bbbb111122223333444455556666777788889999"
    tree_a = "1111111111111111111111111111111111111111"
    tree_b = "2222222222222222222222222222222222222222"

    def _published_coverage(lines: str, functions: str, regions: str, branches: str) -> str:
        return (
            "- Older.\n\n**Tagged-Commit Coverage (`Build & Test` run [`1`](https://github.com/o/r/actions/runs/1) on `bbbb111`, "
            f"Linux Clang `llvm-cov`):** lines `{lines}%` (`9/10`), functions `{functions}%` (`9/10`), "
            f"regions `{regions}%` (`9/10`), branches `{branches}%` (`9/10`).\n"
        )

    same_coverage = _published_coverage("90.00", "95.00", "88.00", "78.00")

    class StubProvider(Provider):
        def __init__(
            self,
            runs: list[RunInfo],
            extra: dict[int, RunInfo],
            arts: dict[int, list[dict]],
            dl_ok: set[str],
            trees: dict[str, str],
            files: dict[str, str],
            prev_tag: str | None = "v2.7.0",
            changed_files: list[str] | None = None,
            dl_files_by_run: dict[tuple[int, str], dict[str, str]] | None = None,
            releases: dict[str, str] | None = None,
            release_bodies: dict[str, str] | None = None,
            today: str = "2026-12-18",
            tag_dates: dict[str, str] | None = None,
            jobs_by_run: dict[int, list[dict]] | None = None,
        ):
            self.runs = runs
            self.extra = {**{r.run_id: r for r in runs}, **extra}
            self.arts = arts
            self.dl_ok = dl_ok
            self.trees = trees
            self.files = files
            self.prev_tag = prev_tag
            self.changed_files = list(changed_files or [])
            self.dl_files_by_run = dict(dl_files_by_run or {})
            self.releases = dict(releases or {})
            self.release_bodies = dict({"v2.7.0": same_coverage} if release_bodies is None else release_bodies)
            self.today = today
            self.tag_dates = dict(tag_dates or {})
            self.jobs_by_run = dict(jobs_by_run or {})

        def _default_full_jobs(self, wf_name: str) -> list[dict]:
            spec: dict[str, tuple[tuple[str, ...], dict[str, list[str]]]] = {
                "Build & Test": (
                    REQUIRED_CI_JOBS,
                    {
                        "macOS ARM64": ["Run CTest (All Local Suites)"],
                        "Code Quality (Docs, Format, Tidy, README Build Commands)": ["Run clang-tidy"],
                    },
                ),
                "TAK 2.3.3 Reference Compatibility": (
                    REQUIRED_MATRIX_COMPAT_JOBS,
                    {"Decoder, Loud Stereo & Integrity Matrix (Linux + Wine)": ["Decoder Matrix (Reference Takc.exe -> takc)"]},
                ),
                "CodeQL": (REQUIRED_CODEQL_JOBS, {"Analyze (C++)": ["Perform CodeQL Analysis"]}),
                "Public Corpus Benchmark": (REQUIRED_BENCH_JOBS, {}),
            }
            if wf_name not in spec:
                return []
            names, extra_steps = spec[wf_name]
            return [
                {"name": n, "conclusion": "success", "steps": [{"name": s, "conclusion": "success"} for s in extra_steps.get(n, [])]}
                for n in names
            ]

        def list_runs_for_sha(self, repo: str, s: str) -> list[RunInfo]:
            return list(self.runs) if s == sha else []

        def list_recent_runs(self, repo: str) -> list[RunInfo]:
            seen = {r.run_id for r in self.runs}
            return list(self.runs) + [r for r in self.extra.values() if r.run_id not in seen]

        def get_run(self, repo: str, run_id: int) -> RunInfo | None:
            return self.extra.get(run_id)

        def list_artifacts(self, repo: str, run_id: int) -> list[dict]:
            return list(self.arts.get(run_id, []))

        def list_jobs(self, repo: str, run_id: int) -> list[dict]:
            if run_id in self.jobs_by_run:
                return list(self.jobs_by_run[run_id])
            for r in self.list_recent_runs(repo):
                if r.run_id == run_id:
                    return self._default_full_jobs(r.name)
            return []

        def download_artifact(self, repo: str, run_id: int, name: str, dest: pathlib.Path) -> bool:
            if name not in self.dl_ok:
                return False
            dest.mkdir(parents=True, exist_ok=True)
            key = (run_id, name)
            if key in self.dl_files_by_run:
                for fn, content in self.dl_files_by_run[key].items():
                    (dest / fn).write_text(content, encoding="utf-8")
                return True
            for fn, content in self.files.items():
                if (
                    (name == COV_ARTIFACT and "coverage" in fn)
                    or (name == TIMING_ARTIFACT and "timing" in fn)
                    or (name.startswith("fuzz-log-fuzz_takx_encode") and fn.startswith("fuzz-"))
                    or (name.startswith("fuzz-log-") and not name.startswith("fuzz-log-fuzz_takx_encode") and fn == "fuzz_run.log")
                ):
                    (dest / fn).write_text(content, encoding="utf-8")
            return True

        def tree_for_ref(self, ref: str) -> str | None:
            return self.trees.get(ref)

        def previous_release_tag(self, current_tag: str) -> str | None:
            return self.prev_tag

        def changed_files_between(self, base_ref: str, head_ref: str) -> list[str]:
            return list(self.changed_files)

        def list_releases(self, repo: str) -> dict[str, str]:
            return dict(self.releases)

        def get_release_body(self, repo: str, tag: str) -> str | None:
            return self.release_bodies.get(tag)

        def utc_today(self) -> str:
            return self.today

        def tag_utc_date(self, tag: str) -> str | None:
            return self.tag_dates.get(tag)

    def make_base():
        runs = [
            RunInfo(48000000001, "Build & Test", "completed", "success", sha, "main", "2026-12-18T01:00:00Z", "https://github.com/o/r/actions/runs/48000000001"),
            RunInfo(48000000002, "TAK 2.3.3 Reference Compatibility", "completed", "success", sha, "main", "2026-12-18T01:00:00Z", "https://github.com/o/r/actions/runs/48000000002"),
            RunInfo(48000000003, "CodeQL", "completed", "success", sha, "main", "2026-12-18T01:00:00Z", "https://github.com/o/r/actions/runs/48000000003"),
            RunInfo(48000000004, "Public Corpus Benchmark", "completed", "success", sha, "main", "2026-12-18T01:00:00Z", "https://github.com/o/r/actions/runs/48000000004"),
            RunInfo(48000000005, "Public Corpus Timing Ratio", "completed", "success", sha, "main", "2026-12-18T01:00:00Z", "https://github.com/o/r/actions/runs/48000000005"),
        ]
        arts = {
            48000000001: [{"name": COV_ARTIFACT, "expired": False}],
            48000000005: [{"name": TIMING_ARTIFACT, "expired": False}],
        }
        trees = {sha: tree_a, "aaaa111": tree_a, old_sha: tree_b, "bbbb111": tree_b, "v2.6.0": tree_b}
        cov_txt = json.dumps({"data": [{"totals": {
            "lines": {"percent": 90.0, "covered": 90, "count": 100},
            "functions": {"percent": 95.0, "covered": 19, "count": 20},
            "regions": {"percent": 88.0, "covered": 88, "count": 100},
            "branches": {"percent": 78.0, "covered": 39, "count": 50},
        }}]})
        tim_txt = json.dumps({"cpu_model": "AMD EPYC 9V45 96-Core Processor", "baseline": {"label": "v2.6.0"}, "methodology": {"runs": 5}, "presets": [
            {"preset": "p4m", "baseline_bytes": 100, "candidate_bytes": 100, "delta_bytes": 0, "encode_ratio": 1.5, "decode_ratio": 1.0}
        ]})
        return runs, arts, trees, {"coverage_summary.json": cov_txt, "timing_ratios.json": tim_txt}

    total = 0

    def run_case(
        label: str,
        mutate: Callable,
        expect_ok: bool,
        *,
        changed_files: list[str] | None = None,
        releases: dict[str, str] | None = None,
        today: str = "2026-12-18",
        prev_body: str = same_coverage,
    ) -> None:
        nonlocal total
        total += 1
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td) / "repo"
            (root / "docs").mkdir(parents=True)
            (root / "CHANGELOG.md").write_text("# CL\n\n## [2.8.0] - 2026-12-18\n- OK on `aaaa111` (run `48000000004`).\n", encoding="utf-8")
            (root / "README.md").write_text("Bench ([48000000004](https://github.com/o/r/actions/runs/48000000004) on `aaaa111`).\n", encoding="utf-8")
            (root / "docs" / "VERIFICATION.md").write_text("| 2026-12-18 | `aaaa111` | `Bench` (`48000000004`) | `2/2` | PASS |\n", encoding="utf-8")
            runs, arts, trees, files = make_base()
            extra: dict[int, RunInfo] = {}
            dl_ok = {COV_ARTIFACT, TIMING_ARTIFACT}
            mutate(root, runs, extra, arts, dl_ok, trees, files)
            prov = StubProvider(
                runs,
                extra,
                arts,
                dl_ok,
                trees,
                files,
                prev_tag="v2.7.0",
                changed_files=changed_files,
                releases=releases,
                release_bodies={"v2.7.0": prev_body},
                today=today,
            )
            notes, errs = generate_notes("o/r", sha, "v2.8.0", "https://github.com/o/r/actions/runs/48000000099", 48000000099, root, prov, pathlib.Path(td) / "work")
            if expect_ok and (errs or not notes or "Tagged-Commit Coverage" not in notes or "Tagged-Commit Timing Ratios" not in notes):
                raise AssertionError(f"self-test [{label}] expected PASS, got errs={errs}")
            if not expect_ok and not errs:
                raise AssertionError(f"self-test [{label}] expected FAIL, got PASS")
            print(f"  [PASS] {label} -> {'OK' if expect_ok else 'REJECTED: ' + errs[0]}")

    run_case("valid_release", lambda *a: None, True)

    fell = _published_coverage("93.60", "95.00", "88.00", "78.00")

    def changelog_entry(text: str) -> Callable:
        def write(ro, r, e, ar, d, t, f):
            (ro / "CHANGELOG.md").write_text(f"# CL\n\n## [2.8.0] - 2026-12-18\n- OK.\n- {text}\n- Faster.\n", encoding="utf-8")
        return write

    run_case("coverage_fell_and_is_not_named", lambda *a: None, False, prev_body=fell)
    run_case("coverage_fell_named_without_figure", changelog_entry("Coverage of lines fell."), False, prev_body=fell)
    run_case("coverage_fell_figure_for_something_else", changelog_entry("Coverage fell.\n- 93.60% of lines are short."), False, prev_body=fell)
    run_case("coverage_fell_and_is_named", changelog_entry("Coverage fell from 93.60%\n  to 90.00% of lines."), True, prev_body=fell)
    run_case("coverage_rose", lambda *a: None, True, prev_body=_published_coverage("80.00", "80.00", "80.00", "70.00"))
    run_case("last_release_without_coverage", lambda *a: None, False, prev_body="- Older.\n")

    def ok_changelog_older_sha_heading(ro, r, e, ar, d, t, f):
        (ro / "CHANGELOG.md").write_text(
            "# CL\n\n## [2.8.0] - 2026-12-18\n- OK on `aaaa111` (run `48000000004`).\n\n"
            "### Changed (Pre-tag Commit, `bbbb111`)\n- Detail.\n",
            encoding="utf-8",
        )
    run_case("changelog_trailing_older_sha_heading_ok", ok_changelog_older_sha_heading, True)

    def _make_enc_log(secs: int = 1820, st_p4m: int = 105, mf_p4m: int = 120) -> str:
        mono = mf_p4m - st_p4m
        return (
            "stat::peak_rss_mb: 512\n"
            f"#200\tDONE   cov: 5000 ft: 15000 corp: 100/10Kb lim: 134 exec/s: 1 rss: 512Mb\n"
            f"Done 200 runs in {secs} second(s)\n"
            f"FUZZ_TAKX_ENCODE_MULTIFRAME_SUMMARY total_inputs=200 p0=100/100 p1=100/100 p2=100/100 p3=100/100 p4=100/100 p4m={mf_p4m}/150\n"
            f"FUZZ_TAKX_ENCODE_CHANNELS_SUMMARY p0=0,100,0,0,0,0 p1=0,100,0,0,0,0 p2=0,100,0,0,0,0 p3=0,100,0,0,0,0 p4=0,100,0,0,0,0 p4m={mono},{st_p4m},0,0,0,0\n"
        )

    def _make_dec_log(secs: int = 601, runs_n: int = 123456) -> str:
        return (
            f"#{runs_n}\tDONE   cov: 5200 ft: 17000 corp: 400/900Kb lim: 4096 exec/s: 205 rss: 480Mb\n"
            f"Done {runs_n} runs in {secs} second(s)\n"
        )

    def _add_fuzz_targets(
        r,
        e,
        ar,
        d,
        f,
        targets: tuple[str, ...],
        *,
        run_sha: str = sha,
        enc_secs: int = 1820,
        enc_st_p4m: int = 105,
        dec_secs: int = 601,
        dec_runs: int = 123456,
        base_id: int = 48000000010,
        dl_by_run: dict[tuple[int, str], dict[str, str]] | None = None,
    ) -> None:
        for idx, tname in enumerate(targets):
            rid = base_id + idx
            fr = RunInfo(
                rid,
                FUZZ_WORKFLOW,
                "completed",
                "success",
                run_sha,
                "main",
                f"2026-12-18T00:{10 + idx:02d}:00Z",
                f"https://github.com/o/r/actions/runs/{rid}",
            )
            r.append(fr)
            e[rid] = fr
            if tname == "fuzz_takx_encode":
                an = "fuzz-log-fuzz_takx_encode-p4m_a"
                ar[rid] = [{"name": an, "expired": False}]
                d.add(an)
                body = _make_enc_log(secs=enc_secs, st_p4m=enc_st_p4m)
                if dl_by_run is not None:
                    dl_by_run[(rid, an)] = {"fuzz-w0.log": body}
                else:
                    f["fuzz-w0.log"] = body
            else:
                an = f"fuzz-log-{tname}"
                ar[rid] = [{"name": an, "expired": False}]
                d.add(an)
                body = _make_dec_log(secs=dec_secs, runs_n=dec_runs)
                if dl_by_run is not None:
                    dl_by_run[(rid, an)] = {"fuzz_run.log": body}
                else:
                    f["fuzz_run.log"] = body

    def _add_fuzz(ro, r, e, ar, d, t, f):
        _add_fuzz_targets(r, e, ar, d, f, ("fuzz_takx_encode", "fuzz_takx_c_decode"))

    total += 1
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td) / "repo"
        (root / "docs").mkdir(parents=True)
        (root / "CHANGELOG.md").write_text("# CL\n\n## [2.8.0] - 2026-12-18\n- OK on `aaaa111` (run `48000000004`).\n", encoding="utf-8")
        (root / "README.md").write_text("Bench ([48000000004](https://github.com/o/r/actions/runs/48000000004) on `aaaa111`).\n", encoding="utf-8")
        (root / "docs" / "VERIFICATION.md").write_text("| 2026-12-18 | `aaaa111` | `Bench` (`48000000004`) | `2/2` | PASS |\n", encoding="utf-8")
        runs, arts, trees, files = make_base()
        extra: dict[int, RunInfo] = {}
        dl_ok = {COV_ARTIFACT, TIMING_ARTIFACT}
        _add_fuzz(root, runs, extra, arts, dl_ok, trees, files)
        prov = StubProvider(runs, extra, arts, dl_ok, trees, files)
        notes, errs = generate_notes("o/r", sha, "v2.8.0", "https://github.com/o/r/actions/runs/48000000099", 48000000099, root, prov, pathlib.Path(td) / "work")
        assert not errs and notes and "Tagged-Commit Fuzzing Runs" in notes, f"errs={errs}"
        assert "p4m=105/120" in notes and "`123,456` runs" in notes and "peak RSS `512 MB`" in notes, notes
        print("  [PASS] fuzz_summary_rendered -> OK")
    run_case("missing_timing_run", lambda ro, r, e, ar, d, t, f: r.pop(), False)
    run_case("missing_bench_run", lambda ro, r, e, ar, d, t, f: r.pop(3), False)
    run_case("failed_build_run", lambda ro, r, e, ar, d, t, f: setattr(r[0], "conclusion", "failure"), False)
    run_case("missing_cov_artifact", lambda ro, r, e, ar, d, t, f: ar[48000000001].clear(), False)
    run_case("expired_timing_artifact", lambda ro, r, e, ar, d, t, f: ar[48000000005][0].update({"expired": True}), False)
    run_case("cov_download_failure", lambda ro, r, e, ar, d, t, f: d.remove(COV_ARTIFACT), False)
    run_case("empty_timing_presets", lambda ro, r, e, ar, d, t, f: f.update({"timing_ratios.json": '{"cpu_model":"AMD EPYC 9V45 96-Core Processor","presets":[]}'}), False)
    run_case("missing_timing_cpu_model_rejected", lambda ro, r, e, ar, d, t, f: f.update({"timing_ratios.json": '{"baseline":{"label":"v2.6.0"},"methodology":{"runs":5},"presets":[{"preset":"p4m","baseline_bytes":100,"candidate_bytes":100,"delta_bytes":0,"encode_ratio":1.5,"decode_ratio":1.0}]}'}), False)

    total += 1
    with tempfile.TemporaryDirectory() as td:
        root = pathlib.Path(td) / "repo"
        (root / "docs").mkdir(parents=True)
        (root / "CHANGELOG.md").write_text("# CL\n\n## [2.8.0] - 2026-12-18\n- OK on `aaaa111` (run `48000000004`).\n", encoding="utf-8")
        (root / "README.md").write_text("Bench ([48000000004](https://github.com/o/r/actions/runs/48000000004) on `aaaa111`).\n", encoding="utf-8")
        (root / "docs" / "VERIFICATION.md").write_text("| 2026-12-18 | `aaaa111` | `Bench` (`48000000004`) | `2/2` | PASS |\n", encoding="utf-8")
        runs, arts, trees, files = make_base()
        t2 = RunInfo(48000000006, "Public Corpus Timing Ratio", "completed", "success", sha, "main", "2026-12-18T02:00:00Z", "https://github.com/o/r/actions/runs/48000000006")
        runs.append(t2)
        arts[48000000006] = [{"name": TIMING_ARTIFACT, "expired": False}]
        dl_by_run = {
            (48000000005, TIMING_ARTIFACT): {"timing_ratios.json": files["timing_ratios.json"]},
            (48000000006, TIMING_ARTIFACT): {"timing_ratios.json": json.dumps({"cpu_model": "AMD EPYC 9V74 80-Core Processor", "baseline": {"label": "v2.6.0"}, "methodology": {"runs": 5}, "presets": [{"preset": "p4m", "baseline_bytes": 100, "candidate_bytes": 100, "delta_bytes": 0, "encode_ratio": 1.6, "decode_ratio": 1.0}]})},
        }
        prov = StubProvider(runs, {}, arts, {COV_ARTIFACT, TIMING_ARTIFACT}, trees, files, dl_files_by_run=dl_by_run)
        notes, errs = generate_notes("o/r", sha, "v2.8.0", "https://github.com/o/r/actions/runs/48000000099", 48000000099, root, prov, pathlib.Path(td) / "work")
        assert not errs and notes, f"errs={errs}"
        assert "48000000005" in notes and "48000000006" in notes, notes
        assert "AMD EPYC 9V45 96-Core Processor" in notes and "AMD EPYC 9V74 80-Core Processor" in notes, notes
        print("  [PASS] multiple_timing_runs_with_cpu_models_rendered -> OK")

    def bad_cited_fail_url(ro, r, e, ar, d, t, f):
        e[48000000055] = RunInfo(48000000055, "Bench", "completed", "failure", sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/48000000055")
        (ro / "README.md").write_text("Bench ([48000000055](https://github.com/o/r/actions/runs/48000000055) on `aaaa111`).\n", encoding="utf-8")
    run_case("cited_failed_run_url_in_readme", bad_cited_fail_url, False)

    def bad_cited_fail_bare_readme(ro, r, e, ar, d, t, f):
        e[48754039459] = RunInfo(48754039459, "Bench", "completed", "failure", old_sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/48754039459")
        (ro / "README.md").write_text("Dropped (CI run 48754039459 on `bbbb111`).\n", encoding="utf-8")
    run_case("cited_failed_bare_id_in_readme", bad_cited_fail_bare_readme, False)

    def bad_cited_fail_bare_changelog(ro, r, e, ar, d, t, f):
        e[48754039459] = RunInfo(48754039459, "Bench", "completed", "failure", old_sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/48754039459")
        (ro / "CHANGELOG.md").write_text("# CL\n\n## [2.8.0] - 2026-12-18\n- OK.\n\n## [2.5.0] - 2026-12-11\n- Dropped (`48754039459` on `bbbb111`).\n", encoding="utf-8")
    run_case("cited_failed_bare_id_in_changelog", bad_cited_fail_bare_changelog, False, releases={"v2.5.0": "2026-12-11"})

    def bad_cited_fail_bare_ledger_unlabeled(ro, r, e, ar, d, t, f):
        e[48754039459] = RunInfo(48754039459, "Bench", "completed", "failure", old_sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/48754039459")
        (ro / "docs" / "VERIFICATION.md").write_text("| 2026-12-11 | `bbbb111` | `Bench` (`48754039459`) | `1/1` | PASS |\n", encoding="utf-8")
    run_case("cited_unlabeled_failed_bare_id_in_ledger", bad_cited_fail_bare_ledger_unlabeled, False)

    def ok_cited_fail_bare_ledger_labeled(ro, r, e, ar, d, t, f):
        e[48754039459] = RunInfo(48754039459, "Bench", "completed", "failure", old_sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/48754039459")
        (ro / "docs" / "VERIFICATION.md").write_text("| 2026-12-11 | `bbbb111` | `Bench` (`48754039459`) | `0/1` | **FAIL**: fetch error |\n", encoding="utf-8")
    run_case("cited_labeled_failed_id_in_ledger_ok", ok_cited_fail_bare_ledger_labeled, True)

    def bad_cited_fail_ledger_wrong_tree(ro, r, e, ar, d, t, f):
        e[48754039459] = RunInfo(48754039459, "Bench", "completed", "failure", old_sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/48754039459")
        (ro / "docs" / "VERIFICATION.md").write_text("| 2026-12-11 | `aaaa111` | `Bench` (`48754039459`) | `0/1` | **FAIL**: fetch error |\n", encoding="utf-8")
    run_case("cited_failed_id_in_ledger_wrong_tree", bad_cited_fail_ledger_wrong_tree, False)

    def bad_cited_tree(ro, r, e, ar, d, t, f):
        e[48000000066] = RunInfo(48000000066, "Bench", "completed", "success", old_sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/48000000066")
        (ro / "README.md").write_text("Bench 48000000066 on `aaaa111`.\n", encoding="utf-8")
    run_case("cited_mismatched_tree_bare", bad_cited_tree, False)

    def ok_cited_old_tree(ro, r, e, ar, d, t, f):
        e[48000000077] = RunInfo(48000000077, "Bench", "completed", "success", old_sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/48000000077")
        (ro / "README.md").write_text("Old bench (48000000077 on `bbbb111`).\n", encoding="utf-8")
    run_case("cited_matching_historical_tree_bare", ok_cited_old_tree, True)

    def ok_all_digit_sha(ro, r, e, ar, d, t, f):
        dig_sha = "75441815e9720000000000000000000000000000"
        t[dig_sha] = tree_b
        t["7544181"] = tree_b
        e[48000000088] = RunInfo(48000000088, "Fuzz", "completed", "success", dig_sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/48000000088")
        (ro / "README.md").write_text("Fuzz ([48000000088](https://github.com/o/r/actions/runs/48000000088) on `7544181`).\n", encoding="utf-8")
    run_case("cited_all_digit_sha_prefix", ok_all_digit_sha, True)

    def ok_job_id_ignored(ro, r, e, ar, d, t, f):
        (ro / "README.md").write_text("Bench (`48000000004`, job `155213013047` on `aaaa111`).\n", encoding="utf-8")
    run_case("job_id_ignored", ok_job_id_ignored, True)

    def bad_mojibake_notes(ro, r, e, ar, d, t, f):
        (ro / "CHANGELOG.md").write_text("# CL\n\n## [2.8.0] - 2026-12-18\n- Bad \u00e2\u20ac\u201d dash.\n", encoding="utf-8")
    run_case("mojibake_rejected", bad_mojibake_notes, False)

    def bad_ctrl_notes(ro, r, e, ar, d, t, f):
        (ro / "CHANGELOG.md").write_text("# CL\n\n## [2.8.0] - 2026-12-18\n- Bad \x07 bell.\n", encoding="utf-8")
    run_case("control_char_rejected", bad_ctrl_notes, False)

    def _add_only_c_fuzz(ro, r, e, ar, d, t, f):
        _add_fuzz_targets(r, e, ar, d, f, ("fuzz_takx_c_decode",), base_id=48000000012)

    def _add_only_enc_fuzz(ro, r, e, ar, d, t, f):
        _add_fuzz_targets(r, e, ar, d, f, ("fuzz_takx_encode",), base_id=48000000013)

    def _add_core_fuzz(ro, r, e, ar, d, t, f):
        _add_fuzz_targets(
            r,
            e,
            ar,
            d,
            f,
            ("fuzz_takx_encode", "fuzz_takx_decode", "fuzz_takxc_decode", "fuzz_takx_c_decode"),
            base_id=48000000020,
        )

    def _add_dec_3_fuzz(ro, r, e, ar, d, t, f):
        _add_fuzz_targets(
            r,
            e,
            ar,
            d,
            f,
            ("fuzz_takx_decode", "fuzz_takxc_decode", "fuzz_takx_c_decode"),
            base_id=48000000024,
        )

    def _add_simd_5_fuzz(ro, r, e, ar, d, t, f):
        _add_fuzz_targets(
            r,
            e,
            ar,
            d,
            f,
            (
                "fuzz_takx_encode",
                "fuzz_takx_decode",
                "fuzz_takxc_decode",
                "fuzz_takx_c_decode",
                "fuzz_tak_decode",
            ),
            base_id=48000000030,
        )

    run_case("encoder_changed_without_fuzz_rejected", lambda *a: None, False, changed_files=["src/takx/takx_subframe.cpp"])
    run_case("encoder_changed_with_only_c_fuzz_rejected", _add_only_c_fuzz, False, changed_files=["src/takx/takx_subframe.cpp"])
    run_case("shared_core_changed_with_only_enc_fuzz_rejected", _add_only_enc_fuzz, False, changed_files=["src/takx/takx_subframe.cpp"])
    run_case("shared_core_changed_with_all_4_targets_ok", _add_core_fuzz, True, changed_files=["src/takx/takx_subframe.cpp"])
    run_case("c_api_changed_without_c_fuzz_rejected", lambda *a: None, False, changed_files=["src/takx/takx_c.cpp"])
    run_case("c_api_changed_with_passing_c_fuzz_ok", _add_only_c_fuzz, True, changed_files=["src/takx/takx_c.cpp"])
    run_case("version_only_change_no_fuzz_required_ok", lambda *a: None, True, changed_files=["include/takx/version.hpp", "CHANGELOG.md"])
    run_case(
        "decoder_120s_run_rejected",
        lambda ro, r, e, ar, d, t, f: _add_fuzz_targets(r, e, ar, d, f, ("fuzz_takx_c_decode",), dec_secs=120, base_id=48000000040),
        False,
        changed_files=["src/takx/takx_c.cpp"],
    )
    run_case(
        "encoder_120s_run_rejected",
        lambda ro, r, e, ar, d, t, f: _add_fuzz_targets(
            r, e, ar, d, f, ("fuzz_takx_encode", "fuzz_takx_c_decode"), enc_secs=120, base_id=48000000041
        ),
        False,
        changed_files=["src/takx/takx_encode.cpp"],
    )
    run_case(
        "encoder_600s_run_rejected",
        lambda ro, r, e, ar, d, t, f: _add_fuzz_targets(
            r, e, ar, d, f, ("fuzz_takx_encode", "fuzz_takx_c_decode"), enc_secs=600, base_id=48000000043
        ),
        False,
        changed_files=["src/takx/takx_encode.cpp"],
    )
    run_case(
        "encoder_low_stereo_mf_rejected",
        lambda ro, r, e, ar, d, t, f: _add_fuzz_targets(
            r, e, ar, d, f, ("fuzz_takx_encode", "fuzz_takx_c_decode"), enc_secs=1820, enc_st_p4m=99, base_id=48000000045
        ),
        False,
        changed_files=["src/takx/takx_encode.cpp"],
    )
    run_case(
        "takx_decode_changed_missing_decoder_target_rejected",
        lambda ro, r, e, ar, d, t, f: _add_fuzz_targets(r, e, ar, d, f, ("fuzz_takx_encode", "fuzz_takx_c_decode"), base_id=48000000047),
        False,
        changed_files=["src/takx/takx_decode.cpp"],
    )
    run_case(
        "takx_decode_changed_all_3_targets_ok",
        _add_dec_3_fuzz,
        True,
        changed_files=["src/takx/takx_decode.cpp"],
    )
    run_case(
        "shared_core_changed_missing_takxc_decode_rejected",
        lambda ro, r, e, ar, d, t, f: _add_fuzz_targets(
            r, e, ar, d, f, ("fuzz_takx_encode", "fuzz_takx_decode", "fuzz_takx_c_decode"), base_id=48000000049
        ),
        False,
        changed_files=["src/takx/takx_subframe.cpp"],
    )
    run_case(
        "simd_changed_missing_tak_decode_rejected",
        _add_core_fuzz,
        False,
        changed_files=["include/takx/simd_primitives.hpp"],
    )
    run_case(
        "simd_changed_all_5_targets_ok",
        _add_simd_5_fuzz,
        True,
        changed_files=["include/takx/simd_primitives.hpp"],
    )
    run_case(
        "byte_reader_changed_missing_io_fuzz_rejected",
        _add_core_fuzz,
        False,
        changed_files=["include/takx/byte_reader.hpp"],
    )
    run_case(
        "fuzz_run_on_other_commit_rejected",
        lambda ro, r, e, ar, d, t, f: _add_fuzz_targets(
            r, e, ar, d, f, ("fuzz_takx_c_decode",), run_sha=old_sha, base_id=48000000054
        ),
        False,
        changed_files=["src/takx/takx_c.cpp"],
    )
    run_case(
        "tak_compat_changed_600s_ok",
        lambda ro, r, e, ar, d, t, f: _add_fuzz_targets(r, e, ar, d, f, ("fuzz_tak_decode",), dec_secs=600, base_id=48000000055),
        True,
        changed_files=["src/tak_compat/tak_decoder.cpp"],
    )
    run_case(
        "tak_compat_changed_121s_rejected",
        lambda ro, r, e, ar, d, t, f: _add_fuzz_targets(r, e, ar, d, f, ("fuzz_tak_decode",), dec_secs=121, base_id=48000000056),
        False,
        changed_files=["src/tak_compat/tak_decoder.cpp"],
    )
    run_case(
        "io_changed_600s_ok",
        lambda ro, r, e, ar, d, t, f: _add_fuzz_targets(r, e, ar, d, f, ("fuzz_io_containers",), dec_secs=600, base_id=48000000057),
        True,
        changed_files=["src/io/native_flac.cpp"],
    )
    run_case(
        "tag_readers_changed_600s_ok",
        lambda ro, r, e, ar, d, t, f: _add_fuzz_targets(r, e, ar, d, f, ("fuzz_tags",), dec_secs=600, base_id=48000000059),
        True,
        changed_files=["src/io/tag_readers.cpp"],
    )
    run_case(
        "tag_readers_changed_fuzz_io_only_rejected",
        lambda ro, r, e, ar, d, t, f: _add_fuzz_targets(r, e, ar, d, f, ("fuzz_io_containers",), dec_secs=600, base_id=48000000060),
        False,
        changed_files=["src/io/tag_readers.cpp"],
    )
    run_case(
        "io_changed_121s_rejected",
        lambda ro, r, e, ar, d, t, f: _add_fuzz_targets(r, e, ar, d, f, ("fuzz_io_containers",), dec_secs=121, base_id=48000000058),
        False,
        changed_files=["src/io/native_flac.cpp"],
    )

    total += 1
    repo_root = pathlib.Path(__file__).resolve().parent.parent
    checked_paths: list[str] = []
    for sub in ("include/takx", "src/takx", "include/tak_decoder", "src/tak_compat", "include/tak_io", "src/io"):
        sp = repo_root / sub
        if sp.is_dir():
            for fp in sorted(sp.rglob("*")):
                if fp.is_file() and fp.suffix in (".h", ".hpp", ".cpp"):
                    rel = fp.relative_to(repo_root).as_posix()
                    if rel != "include/takx/version.hpp":
                        checked_paths.append(rel)
    for tname in ALL_FUZZ_TARGETS:
        hp = repo_root / "tests" / "fuzz" / f"{tname}.cpp"
        if hp.is_file():
            checked_paths.append(hp.relative_to(repo_root).as_posix())
    assert checked_paths, "expected non-empty list of repository fuzzed files"
    for rp in checked_paths:
        mapped = required_fuzz_targets_for_paths([rp])
        assert mapped, f"unmapped fuzzed file: {rp}"
        unknown = set(mapped) - set(ALL_FUZZ_TARGETS)
        assert not unknown, f"unknown fuzz targets {unknown} for {rp}"
    assert not required_fuzz_targets_for_paths(["include/takx/version.hpp"]), "version.hpp should require no fuzz target"
    print(f"  [PASS] mapping_covers_all_repo_fuzzed_files -> OK ({len(checked_paths)} files)")

    def bad_cmake_run(ro, r, e, ar, d, t, f):
        e[50374309540] = RunInfo(50374309540, "Fuzz", "completed", "failure", old_sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/50374309540")
        (ro / "CMakeLists.txt").write_text("# Measured (run 50374309540 on `bbbb111`)\n", encoding="utf-8")
    run_case("cited_failed_bare_id_in_cmakelists", bad_cmake_run, False)

    def bad_wf_run(ro, r, e, ar, d, t, f):
        e[50371865644] = RunInfo(50371865644, "Fuzz", "completed", "failure", old_sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/50371865644")
        wf = ro / ".github" / "workflows"
        wf.mkdir(parents=True)
        (wf / "fuzz.yml").write_text("# Isolated probe run 50371865644 on `bbbb111`\n", encoding="utf-8")
    run_case("cited_failed_bare_id_in_workflow", bad_wf_run, False)

    def bad_asset_json_run(ro, r, e, ar, d, t, f):
        e[48754039459] = RunInfo(48754039459, "Bench", "completed", "failure", old_sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/48754039459")
        ad = ro / "docs" / "assets"
        ad.mkdir(parents=True)
        (ad / "benchmark_public.json").write_text(json.dumps({"note": "CI run 48754039459"}), encoding="utf-8")
    run_case("cited_failed_bare_id_in_json_asset", bad_asset_json_run, False)

    def ok_asset_json_commit(ro, r, e, ar, d, t, f):
        e[50407028762] = RunInfo(50407028762, "Build & Test", "completed", "success", old_sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/50407028762")
        ad = ro / "docs" / "assets"
        ad.mkdir(parents=True)
        (ad / "coverage_summary.json").write_text(json.dumps({"commit": old_sha, "ci_run": "https://github.com/o/r/actions/runs/50407028762"}, indent=2), encoding="utf-8")
    run_case("cited_ok_url_with_json_commit_field", ok_asset_json_commit, True)

    def bad_asset_json_wrong_commit(ro, r, e, ar, d, t, f):
        e[50407028762] = RunInfo(50407028762, "Build & Test", "completed", "success", old_sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/50407028762")
        ad = ro / "docs" / "assets"
        ad.mkdir(parents=True)
        (ad / "coverage_summary.json").write_text(json.dumps({"commit": sha, "ci_run": "https://github.com/o/r/actions/runs/50407028762"}, indent=2), encoding="utf-8")
    run_case("cited_wrong_commit_in_json_asset", bad_asset_json_wrong_commit, False)

    run_case("wrong_current_changelog_date_rejected", lambda *a: None, False, today="2026-12-19")

    def bad_published_date(ro, r, e, ar, d, t, f):
        (ro / "CHANGELOG.md").write_text(
            "# CL\n\n## [2.8.0] - 2026-12-18\n- OK on `aaaa111` (run `48000000004`).\n\n"
            "## [2.7.0] - 2026-12-17\n- Older.\n",
            encoding="utf-8",
        )
    run_case(
        "wrong_published_changelog_date_rejected",
        bad_published_date,
        False,
        releases={"v2.7.0": "2026-12-18"},
    )
    run_case(
        "published_current_tag_matching_pub_date_ok",
        lambda *a: None,
        True,
        releases={"v2.8.0": "2026-12-18"},
        today="2026-12-20",
    )

    total += 1
    _cl_runs, _cl_arts, _cl_trees, _cl_files = make_base()
    _cl_prov = StubProvider(_cl_runs, {}, _cl_arts, set(), _cl_trees, _cl_files, releases={"v2.7.0": "2026-12-17"}, today="2026-12-18")
    _cl_errs: list[str] = []
    check_changelog_dates("o/r", "v2.8.0", "# CL\n\n## [2.8.0]\n- Unreleased.\n\n## [2.7.0] - 2026-12-17\n- Older.\n", _cl_prov, _cl_errs, require_current_dated=False)
    if _cl_errs:
        raise AssertionError(f"self-test [undated_current_changelog_ok_in_cited_mode] expected PASS, got errs={_cl_errs}")
    print("  [PASS] undated_current_changelog_ok_in_cited_mode -> OK")

    total += 1
    _cur_dated_errs: list[str] = []
    check_changelog_dates(
        "o/r",
        "v2.8.0",
        "# CL\n\n## [2.8.0] - 2026-12-19\n- Premature date.\n",
        _cl_prov,
        _cur_dated_errs,
        require_current_dated=False,
    )
    if not _cur_dated_errs or "unpublished current version" not in _cur_dated_errs[0]:
        raise AssertionError(
            f"self-test [dated_unpublished_current_rejected_in_cited_mode] expected FAIL, got errs={_cur_dated_errs}"
        )
    print(f"  [PASS] dated_unpublished_current_rejected_in_cited_mode -> REJECTED: {_cur_dated_errs[0]}")

    def undated_current_cl(ro, r, e, ar, d, t, f):
        (ro / "CHANGELOG.md").write_text(
            "# CL\n\n## [2.8.0]\n- OK on `aaaa111` (run `48000000004`).\n",
            encoding="utf-8",
        )
    run_case("undated_current_changelog_rejected_in_gate_mode", undated_current_cl, False)

    total += 1
    _unpub_text = "# CL\n\n## [2.8.0]\n- Unreleased.\n\n## [2.11.2] - 2026-12-20\n- Never tagged.\n"
    _unpub_errs_cited: list[str] = []
    _unpub_errs_gate: list[str] = []
    check_changelog_dates("o/r", "v2.8.0", _unpub_text, _cl_prov, _unpub_errs_cited, require_current_dated=False)
    check_changelog_dates("o/r", "v2.8.0", _unpub_text, _cl_prov, _unpub_errs_gate, require_current_dated=True)
    if not _unpub_errs_cited or not _unpub_errs_gate:
        raise AssertionError(
            f"self-test [dated_unpublished_other_version_rejected] expected FAIL in both modes, "
            f"got cited={_unpub_errs_cited}, gate={_unpub_errs_gate}"
        )
    print(f"  [PASS] dated_unpublished_other_version_rejected -> REJECTED: {_unpub_errs_cited[0]}")

    # Tag-UTC-date checks: compare against the tag's UTC day, never the job-run day.
    _td_prov = StubProvider(
        _cl_runs, {}, _cl_arts, set(), _cl_trees, _cl_files,
        releases={"v2.7.0": "2026-12-17"}, today="2026-12-23", tag_dates={"v2.13.0": "2026-12-22"},
    )
    total += 1
    _td_ok_errs: list[str] = []
    check_changelog_dates("o/r", "v2.13.0", "# CL\n\n## [2.13.0] - 2026-12-22\n- Release.\n", _td_prov, _td_ok_errs, require_current_dated=True)
    if _td_ok_errs:
        raise AssertionError(f"self-test [tag_utc_date_after_midnight_ok] expected PASS, got errs={_td_ok_errs}")
    print("  [PASS] tag_utc_date_after_midnight_ok -> OK")

    total += 1
    _td_bad_errs: list[str] = []
    check_changelog_dates("o/r", "v2.13.0", "# CL\n\n## [2.13.0] - 2026-12-23\n- Wrong day.\n", _td_prov, _td_bad_errs, require_current_dated=True)
    if not _td_bad_errs or "tag v2.13.0 UTC date is 2026-12-22" not in _td_bad_errs[0]:
        raise AssertionError(f"self-test [tag_utc_date_mismatch_rejected] expected FAIL, got errs={_td_bad_errs}")
    print(f"  [PASS] tag_utc_date_mismatch_rejected -> REJECTED: {_td_bad_errs[0]}")

    _td_pub_prov = StubProvider(
        _cl_runs, {}, _cl_arts, set(), _cl_trees, _cl_files,
        releases={"v2.13.0": "2026-12-23"}, today="2026-12-23", tag_dates={"v2.13.0": "2026-12-22"},
    )
    total += 1
    _td_pub_ok_cited: list[str] = []
    _td_pub_ok_gate: list[str] = []
    check_changelog_dates("o/r", "v2.13.0", "# CL\n\n## [2.13.0] - 2026-12-22\n- Release.\n", _td_pub_prov, _td_pub_ok_cited, require_current_dated=False)
    check_changelog_dates("o/r", "v2.13.0", "# CL\n\n## [2.13.0] - 2026-12-22\n- Release.\n", _td_pub_prov, _td_pub_ok_gate, require_current_dated=True)
    if _td_pub_ok_cited or _td_pub_ok_gate:
        raise AssertionError(
            f"self-test [published_tag_utc_date_after_midnight_ok] expected PASS in both modes, "
            f"got cited={_td_pub_ok_cited}, gate={_td_pub_ok_gate}"
        )
    print("  [PASS] published_tag_utc_date_after_midnight_ok -> OK")

    total += 1
    _td_pub_bad_cited: list[str] = []
    _td_pub_bad_gate: list[str] = []
    check_changelog_dates("o/r", "v2.13.0", "# CL\n\n## [2.13.0] - 2026-12-23\n- Wrong day.\n", _td_pub_prov, _td_pub_bad_cited, require_current_dated=False)
    check_changelog_dates("o/r", "v2.13.0", "# CL\n\n## [2.13.0] - 2026-12-23\n- Wrong day.\n", _td_pub_prov, _td_pub_bad_gate, require_current_dated=True)
    if (
        not _td_pub_bad_cited
        or "tag v2.13.0 UTC date is 2026-12-22" not in _td_pub_bad_cited[0]
        or not _td_pub_bad_gate
        or "tag v2.13.0 UTC date is 2026-12-22" not in _td_pub_bad_gate[0]
    ):
        raise AssertionError(
            f"self-test [published_tag_utc_date_mismatch_rejected] expected FAIL in both modes, "
            f"got cited={_td_pub_bad_cited}, gate={_td_pub_bad_gate}"
        )
    print(f"  [PASS] published_tag_utc_date_mismatch_rejected -> REJECTED: {_td_pub_bad_cited[0]}")

    # README competitor timing freshness self-tests.
    def _run_fresh_case(label: str, tag: str, takc_ver: str, readme_txt: str, expect_ok: bool) -> None:
        nonlocal total
        total += 1
        with tempfile.TemporaryDirectory() as _ftd:
            _fr = pathlib.Path(_ftd)
            (_fr / "docs" / "assets").mkdir(parents=True)
            _doc = json.dumps({"tool_versions": {"takc": f"TAKC 2.3.3 / TAK-X v2.1 (TAKX Audio Codec {takc_ver})"}})
            (_fr / "docs" / "assets" / "competitor_timing_win64_run1.json").write_text(_doc, encoding="utf-8")
            (_fr / "docs" / "assets" / "competitor_timing_win64_run2.json").write_text(_doc, encoding="utf-8")
            (_fr / "README.md").write_text(readme_txt, encoding="utf-8")
            _fe: list[str] = []
            check_readme_figure_freshness(_fr, tag, _fe)
            if expect_ok and _fe:
                raise AssertionError(f"self-test [{label}] expected PASS, got errs={_fe}")
            if not expect_ok and not _fe:
                raise AssertionError(f"self-test [{label}] expected FAIL, got PASS")
            print(f"  [PASS] {label} -> {'OK' if expect_ok else 'REJECTED: ' + _fe[0]}")

    _rm_no_reason = (
        "### Encode & Decode Speed Ratios vs FLAC -8 and Reference TAK 2.3.3 (CI, Windows x64)\n"
        "Old numbers.\n"
        "<!-- COMPETITOR_TIMING_TABLE_END -->\n"
    )
    _rm_with_reason = (
        "### Encode & Decode Speed Ratios vs FLAC -8 and Reference TAK 2.3.3 (CI, Windows x64)\n"
        "Measured on 2.11.1; encoder speed is unchanged from 2.11.1.\n"
        "<!-- COMPETITOR_TIMING_TABLE_END -->\n"
    )
    _run_fresh_case("readme_freshness_current_version_ok", "v2.13.0", "2.13.0", _rm_no_reason, True)
    _run_fresh_case("readme_freshness_older_unexplained_rejected", "v2.13.0", "2.11.1", _rm_no_reason, False)
    _run_fresh_case("readme_freshness_older_explained_ok", "v2.13.0", "2.11.1", _rm_with_reason, True)

    def bad_hosted_time_in_release_notes(ro, r, e, ar, d, t, f):
        (ro / "CHANGELOG.md").write_text(
            "# CL\n\n## [2.8.0] - 2026-12-18\n- Elapsed 118.80 s -> 126.09 s on `aaaa111`.\n",
            encoding="utf-8",
        )
    run_case("planted_hosted_runner_time_in_release_notes_rejected", bad_hosted_time_in_release_notes, False)

    def run_pub_case(label: str, tags: list[str], bodies: dict[str, str], expect_ok: bool) -> None:
        nonlocal total
        total += 1
        runs, arts, trees, files = make_base()
        trees["v2.8.0"] = tree_a
        trees["v2.7.0"] = tree_b
        extra = {
            48000000101: RunInfo(48000000101, "Bench", "completed", "success", old_sha, "main", "2026-12-17T00:00:00Z", "https://github.com/o/r/actions/runs/48000000101"),
            48000000102: RunInfo(48000000102, "Bench", "completed", "success", old_sha, "main", "2026-12-17T01:00:00Z", "https://github.com/o/r/actions/runs/48000000102"),
            48000000103: RunInfo(48000000103, "Bench", "completed", "failure", sha, "main", "2026-12-18T02:00:00Z", "https://github.com/o/r/actions/runs/48000000103"),
        }
        prov = StubProvider(runs, extra, arts, {COV_ARTIFACT, TIMING_ARTIFACT}, trees, files, release_bodies=bodies)
        errs: list[str] = []
        verify_published_release_notes("o/r", tags, prov, errs)
        if expect_ok and errs:
            raise AssertionError(f"self-test [{label}] expected PASS, got errs={errs}")
        if not expect_ok and not errs:
            raise AssertionError(f"self-test [{label}] expected FAIL, got PASS")
        print(f"  [PASS] {label} -> {'OK' if expect_ok else 'REJECTED: ' + errs[0]}")

    run_pub_case(
        "published_notes_valid_ok",
        ["v2.7.0", "v2.8.0"],
        {
            "v2.7.0": "Release on `bbbb111`: run 48000000101 passed.\n",
            "v2.8.0": (
                "Release run 48000000004 passed.\n"
                "On `bbbb111`, runs passed (48000000101 note one; 48000000102 note two).\n"
            ),
        },
        True,
    )
    run_pub_case(
        "published_notes_planted_other_commit_rejected",
        ["v2.8.0"],
        {"v2.8.0": "Release run 48000000004.\n- Planted other-commit run 48000000101.\n"},
        False,
    )
    run_pub_case(
        "published_notes_planted_wrong_named_commit_rejected",
        ["v2.8.0"],
        {"v2.8.0": "On `aaaa111`, run 48000000101 passed.\n"},
        False,
    )
    run_pub_case(
        "published_notes_planted_bad_run_in_paren_list_rejected",
        ["v2.8.0"],
        {"v2.8.0": "On `bbbb111`, runs passed (48000000101 ok; 48000000004 wrong tree).\n"},
        False,
    )
    run_pub_case(
        "published_notes_planted_failed_run_rejected",
        ["v2.8.0"],
        {"v2.8.0": "Release run 48000000103.\n"},
        False,
    )
    run_pub_case(
        "published_notes_missing_release_rejected",
        ["v9.9.9"],
        {},
        False,
    )
    run_pub_case(
        "published_notes_mojibake_rejected",
        ["v2.8.0"],
        {"v2.8.0": "Bad \u00e2\u20ac\u201d dash with run 48000000004.\n"},
        False,
    )

    # Dynamic published-tag discovery self-tests.
    def _run_discover_case(label: str, releases: dict[str, str], min_tag: str, bodies: dict[str, str], expect_tags: list[str], expect_ok: bool) -> None:
        nonlocal total
        total += 1
        runs, arts, trees, files = make_base()
        for tg in releases:
            trees[tg] = tree_a
        prov = StubProvider(runs, {}, arts, {COV_ARTIFACT, TIMING_ARTIFACT}, trees, files, releases=releases, release_bodies=bodies)
        errs: list[str] = []
        tags = discover_published_tags("o/r", prov, min_tag, errs)
        if tags != expect_tags:
            raise AssertionError(f"self-test [{label}] expected tags={expect_tags}, got {tags} (errs={errs})")
        if tags:
            verify_published_release_notes("o/r", tags, prov, errs)
        if expect_ok and errs:
            raise AssertionError(f"self-test [{label}] expected PASS, got errs={errs}")
        if not expect_ok and not errs:
            raise AssertionError(f"self-test [{label}] expected FAIL, got PASS")
        print(f"  [PASS] {label} -> {'OK ' + str(tags) if expect_ok else 'REJECTED: ' + errs[0]}")

    _run_discover_case(
        "published_notes_discover_includes_v2120",
        {"v2.10.0": "2026-12-19", "v2.11.0": "2026-12-20", "v2.11.1": "2026-12-20", "v2.12.0": "2026-12-22"},
        "v2.11.0",
        {
            "v2.11.0": "Release run 48000000004.\n",
            "v2.11.1": "Release run 48000000004.\n",
            "v2.12.0": "Release run 48000000004.\n",
        },
        ["v2.11.0", "v2.11.1", "v2.12.0"],
        True,
    )
    _run_discover_case(
        "published_notes_discover_rejects_bad_v2120",
        {"v2.11.0": "2026-12-20", "v2.12.0": "2026-12-22"},
        "v2.11.0",
        {
            "v2.11.0": "Release run 48000000004.\n",
            "v2.12.0": "Bad \u00e2\u20ac\u201d dash with run 48000000004.\n",
        },
        ["v2.11.0", "v2.12.0"],
        False,
    )
    _run_discover_case(
        "published_notes_discover_empty_rejected",
        {"v2.10.0": "2026-12-19"},
        "v2.11.0",
        {},
        [],
        False,
    )

    # Same-tree release-gate acceptance/rejection cases (CI budget support).
    def _run_same_tree_case(label: str, pr_sha: str, pr_tree: str, pr_jobs: list[dict] | None, expect_ok: bool) -> None:
        nonlocal total
        total += 1
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td) / "repo"
            (root / "docs").mkdir(parents=True)
            (root / "CHANGELOG.md").write_text("# CL\n\n## [2.8.0] - 2026-12-18\n- OK on `aaaa111` (run `48000000004`).\n", encoding="utf-8")
            (root / "README.md").write_text("Bench ([48000000004](https://github.com/o/r/actions/runs/48000000004) on `aaaa111`).\n", encoding="utf-8")
            (root / "docs" / "VERIFICATION.md").write_text("| 2026-12-18 | `aaaa111` | `Bench` (`48000000004`) | `2/2` | PASS |\n", encoding="utf-8")
            runs, arts, trees, files = make_base()
            # Replace main Build & Test with a skipped-same-tree run and add PR Build & Test.
            pr_rid = 48000000201
            trees[pr_sha] = pr_tree
            extra = {
                pr_rid: RunInfo(pr_rid, "Build & Test", "completed", "success", pr_sha, "feat/x", "2026-12-18T00:30:00Z", f"https://github.com/o/r/actions/runs/{pr_rid}")
            }
            arts[48000000001] = []  # main push run skipped same-tree, no cov artifact
            arts[pr_rid] = [{"name": COV_ARTIFACT, "expired": False}]
            jobs_by_run = {
                48000000001: [{"name": "Code Quality (Docs, Format, Tidy, README Build Commands)", "conclusion": "success", "steps": [{"name": "Report skipped (same-tree full run)", "conclusion": "success"}]}],
            }
            if pr_jobs is not None:
                jobs_by_run[pr_rid] = pr_jobs
            prov = StubProvider(runs, extra, arts, {COV_ARTIFACT, TIMING_ARTIFACT}, trees, files, jobs_by_run=jobs_by_run)
            notes, errs = generate_notes("o/r", sha, "v2.8.0", "https://github.com/o/r/actions/runs/48000000099", 48000000099, root, prov, pathlib.Path(td) / "work")
            ok = (not errs and notes is not None) if expect_ok else bool(errs)
            if ok:
                print(f"  [PASS] {label} -> {'OK' if expect_ok else 'REJECTED: ' + errs[0]}")
            else:
                print(f"  [FAIL] {label} -> expect_ok={expect_ok}, errs={errs}", file=sys.stderr)
                raise AssertionError(label)

    _run_same_tree_case("same_tree_pr_full_runs_accepted_when_main_skipped", "cccc3333cccc3333cccc3333cccc3333cccc3333", tree_a, None, True)
    _run_same_tree_case(
        "same_tree_draft_run_rejected_when_main_skipped",
        "cccc3333cccc3333cccc3333cccc3333cccc3333",
        tree_a,
        [
            {"name": "Code Quality (Docs, Format, Tidy, README Build Commands)", "conclusion": "success", "steps": [{"name": "Run clang-tidy", "conclusion": "success"}]},
            {"name": "Linux x64 (GCC)", "conclusion": "success", "steps": []},
            {"name": "Windows x64 (MSVC)", "conclusion": "success", "steps": []},
        ],
        False,
    )
    _run_same_tree_case("different_tree_pr_run_rejected", "dddd4444dddd4444dddd4444dddd4444dddd4444", tree_b, None, False)

    # Local release-depth fuzz-logs verification cases (weekly fuzz.yml self-check).
    def _write_good_fuzz_logs_tree(
        base: pathlib.Path,
        *,
        non_enc_secs: int = 605,
        enc_secs: int = 1805,
        stereo_mf: int = 120,
        omit_target: str | None = None,
        plant_crash_in: str | None = None,
    ) -> None:
        base.mkdir(parents=True, exist_ok=True)
        for t in ALL_FUZZ_TARGETS:
            if t == omit_target:
                continue
            if t == "fuzz_takx_encode":
                sdir = base / "fuzz-log-fuzz_takx_encode-p0p1p2"
                sdir.mkdir(parents=True, exist_ok=True)
                (sdir / "fuzz-all.log").write_text(_make_enc_log(secs=enc_secs, st_p4m=stereo_mf, mf_p4m=max(stereo_mf + 10, 120)), encoding="utf-8")
                if plant_crash_in == t:
                    (sdir / "crash-deadbeef").write_bytes(b"boom")
            else:
                tdir = base / f"fuzz-log-{t}"
                tdir.mkdir(parents=True, exist_ok=True)
                (tdir / "fuzz_run.log").write_text(_make_dec_log(secs=non_enc_secs), encoding="utf-8")
                if plant_crash_in == t:
                    (tdir / "timeout-0123").write_bytes(b"hang")

    for fl_label, kw, expect_ok in (
        ("fuzz_logs_all6_release_depth_ok", {}, True),
        ("fuzz_logs_short_non_encode_rejected", {"non_enc_secs": 120}, False),
        ("fuzz_logs_short_encode_shard_rejected", {"enc_secs": 900}, False),
        ("fuzz_logs_low_stereo_mf_rejected", {"stereo_mf": 40}, False),
        ("fuzz_logs_missing_target_rejected", {"omit_target": "fuzz_io_containers"}, False),
        ("fuzz_logs_planted_crash_rejected", {"plant_crash_in": "fuzz_takx_decode"}, False),
    ):
        total += 1
        with tempfile.TemporaryDirectory() as td:
            ldir = pathlib.Path(td) / "all_fuzz_logs"
            _write_good_fuzz_logs_tree(ldir, **kw)
            errs, sums = verify_fuzz_logs_dir(ldir, list(ALL_FUZZ_TARGETS))
            ok = (not errs and len(sums) == len(ALL_FUZZ_TARGETS)) if expect_ok else bool(errs)
            if ok:
                print(f"  [PASS] {fl_label} -> {'OK' if expect_ok else 'REJECTED: ' + errs[0]}")
            else:
                print(f"  [FAIL] {fl_label} -> expect_ok={expect_ok}, errs={errs}, sums={sums}", file=sys.stderr)
                raise AssertionError(fl_label)

    print(f"SUMMARY [verify_release_notes_self_test]: PASS={total}, FAIL=0, TOTAL={total}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=("gate", "cited", "fuzz", "fuzz-logs", "published-notes", "generate", "self-test"), required=True)
    ap.add_argument("--repo", default=os.environ.get("GH_REPO", ""))
    ap.add_argument("--sha", default=os.environ.get("TARGET_SHA", ""))
    ap.add_argument("--tag", default=os.environ.get("RELEASE_TAG", ""))
    ap.add_argument("--published-tag", action="append", default=[], help="Published release tag(s) for --mode published-notes")
    ap.add_argument("--min-published-tag", default="", help="Discover all published GitHub Releases >= this semver tag (e.g. v2.11.0)")
    ap.add_argument("--notes-file", default="", help="Optional local notes file for --mode published-notes (single tag)")
    ap.add_argument("--log-dir", default="", help="Directory of downloaded fuzz-log-* artifacts for --mode fuzz-logs")
    ap.add_argument("--targets", default="all", help="Comma-separated targets or 'all' for --mode fuzz-logs")
    ap.add_argument("--release-run-url", default=os.environ.get("RELEASE_RUN_URL", ""))
    ap.add_argument("--release-run-id", default=os.environ.get("GITHUB_RUN_ID", ""))
    ap.add_argument("--out", default="dist/RELEASE_NOTES.md")
    ap.add_argument("--repo-root", default=".")
    ap.add_argument("--no-ledger", action="store_true", help="Skip docs/VERIFICATION.md in --mode cited")
    ap.add_argument("--runs-only", action="store_true", help="Leave the changelog dates to check_docs.py in --mode cited")
    args = ap.parse_args()

    if args.mode == "self-test":
        return run_self_test()

    if args.mode == "fuzz-logs":
        if not args.log_dir:
            print("ERROR: --log-dir is required for --mode fuzz-logs", file=sys.stderr)
            return 2
        if args.targets.strip().lower() == "all":
            targets = list(ALL_FUZZ_TARGETS)
        else:
            targets = [t.strip() for t in args.targets.split(",") if t.strip()]
        if not targets:
            print("ERROR: --targets resolved to empty list", file=sys.stderr)
            return 2
        errors, summaries = verify_fuzz_logs_dir(pathlib.Path(args.log_dir), targets)
        for s in summaries:
            print(f"  [PASS] {s}")
        if errors:
            for e in errors:
                print(f"  [FAIL] {e}", file=sys.stderr)
            print(f"FAIL [fuzz-logs]: {len(errors)} error(s) across {len(targets)} target(s).", file=sys.stderr)
            return 1
        print(f"PASS [fuzz-logs]: verified {len(summaries)}/{len(targets)} fuzz target(s) at release depth.")
        return 0

    if args.mode == "published-notes":
        root = pathlib.Path(args.repo_root).resolve()
        if not args.repo:
            print("ERROR: --repo is required for --mode published-notes", file=sys.stderr)
            return 2
        prov = LiveProvider(root, args.repo)
        errors: list[str] = []
        if args.published_tag:
            tags = list(args.published_tag)
        elif args.min_published_tag:
            tags = discover_published_tags(args.repo, prov, args.min_published_tag, errors)
        elif args.tag:
            tags = [args.tag]
        else:
            print("ERROR: --published-tag, --min-published-tag, or --tag is required", file=sys.stderr)
            return 2
        if errors:
            for e in errors:
                print(f"  [FAIL] {e}", file=sys.stderr)
            return 1
        nf = pathlib.Path(args.notes_file) if args.notes_file else None
        checked = verify_published_release_notes(args.repo, tags, prov, errors, notes_file=nf)
        if errors:
            for e in errors:
                print(f"  [FAIL] {e}", file=sys.stderr)
            print(f"FAIL [published-notes]: {len(errors)} error(s) across {checked} citation(s) in {tags}.", file=sys.stderr)
            return 1
        print(f"PASS [published-notes]: verified {checked} citation(s) across {tags}.")
        return 0

    if not args.repo or not args.sha or not args.tag:
        print("ERROR: --repo, --sha, and --tag are required", file=sys.stderr)
        return 2

    root = pathlib.Path(args.repo_root).resolve()
    prov = LiveProvider(root, args.repo)
    rid = int(args.release_run_id) if str(args.release_run_id).isdigit() else None

    if args.mode == "cited":
        errors: list[str] = []
        sources = default_doc_sources(root, include_ledger=not args.no_ledger)
        checked = verify_cited_runs(
            repo=args.repo,
            target_sha=args.sha,
            current_tag=args.tag,
            current_release_run_id=rid,
            sources=sources,
            provider=prov,
            errors=errors,
            allow_in_progress_ledger=False,
        )
        ver = args.tag[1:] if args.tag.startswith("v") else args.tag
        cl = (root / "CHANGELOG.md").read_text(encoding="utf-8")
        check_text_encoding(f"CHANGELOG.md[{ver}]", extract_changelog_section(cl, ver), errors)
        if not args.runs_only:
            check_changelog_dates(args.repo, args.tag, cl, prov, errors, require_current_dated=False)
        if errors:
            for e in errors:
                print(f"  [FAIL] {e}", file=sys.stderr)
            print(f"FAIL [cited-runs]: {len(errors)} error(s) across {checked} citation(s).", file=sys.stderr)
            return 1
        print(f"PASS [cited-runs]: all {checked} URL and bare run ID citations verified across {[s[0] for s in sources]}.")
        return 0

    if args.mode == "fuzz":
        errors: list[str] = []
        runs = prov.list_runs_for_sha(args.repo, args.sha)
        verified = check_fuzz_gate(args.repo, args.sha, args.tag, prov, runs, errors)
        if errors:
            for e in errors:
                print(f"  [FAIL] {e}", file=sys.stderr)
            print(f"FAIL [fuzz-gate]: {len(errors)} error(s) on {args.sha[:12]}.", file=sys.stderr)
            return 1
        print(f"PASS [fuzz-gate]: verified {len(verified)} required fuzz target(s) on {args.sha[:12]}: {verified}.")
        return 0

    if args.mode == "gate":
        errors: list[str] = []
        _, _, passed = check_gate(args.repo, args.sha, args.tag, root, prov, errors)
        for r in passed:
            print(f"  [PASS] {r.name}: run {r.run_id} ({r.head_sha[:12]})")
        if errors:
            for e in errors:
                print(f"  [FAIL] {e}", file=sys.stderr)
            return 1
        print(f"PASS [release-gate]: all required workflows, artifacts, and cited runs verified for {args.tag} ({args.sha[:12]}).")
        return 0

    with tempfile.TemporaryDirectory(prefix="takx_rel_notes_") as td:
        notes, errors = generate_notes(
            repo=args.repo,
            target_sha=args.sha,
            tag=args.tag,
            release_run_url=args.release_run_url,
            release_run_id=rid,
            repo_root=root,
            provider=prov,
            work_dir=pathlib.Path(td),
        )
    if errors or notes is None:
        for e in errors:
            print(f"  [FAIL] {e}", file=sys.stderr)
        return 1
    out_path = pathlib.Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(notes, encoding="utf-8", newline="\n")
    print(f"PASS [release-notes]: wrote {out_path} ({len(notes)} bytes) for {args.tag} ({args.sha[:12]}).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
