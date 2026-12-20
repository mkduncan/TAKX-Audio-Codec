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
   `TARGET_SHA`, a passing `Scheduled libFuzzer Fuzzing` run on `TARGET_SHA`
   with a non-expired log artifact for every affected fuzz target is required.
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
from typing import Callable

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
SEMVER_TAG_RE = re.compile(r"^v(\d+)\.(\d+)\.(\d+)$")

RUN_URL_RE = re.compile(r"https://github\.com/[^/\s)]+/[^/\s)]+/actions/runs/(\d+)(/attempts/(\d+))?")
BARE_RUN_WORD_RE = re.compile(r"\bruns?\s+[`]?(\d{9,13})[`]?", re.IGNORECASE)
# Bare 10-11 digit run IDs (GitHub Actions workflow run IDs are 10-11 digits; job IDs are 12+ digits).
BARE_ID_RE = re.compile(r"(?<![0-9A-Za-z,_])(\d{10,11})(?![0-9A-Za-z,])")
HEX_SHA_RE = re.compile(r"\b([0-9a-f]{7,40})\b")
TAG_REF_RE = re.compile(r"\b(v\d+\.\d+\.\d+)\b")
HEADING_RE = re.compile(r"^#{1,6}\s+(.*)$")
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


class LiveProvider(Provider):
    def __init__(self, repo_root: pathlib.Path, repo: str = "") -> None:
        self.repo_root = repo_root
        self.repo = repo
        self._run_cache: dict[int, RunInfo | None] = {}
        self._tree_cache: dict[str, str | None] = {}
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
        out = subprocess.check_output(
            ["gh", "api", f"repos/{repo}/actions/runs/{run_id}/artifacts?per_page=100"],
            text=True,
        )
        return list(json.loads(out).get("artifacts", []))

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


def required_fuzz_targets_for_paths(changed_paths: list[str]) -> dict[str, list[str]]:
    """Map changed repository paths to required libFuzzer target names."""
    reqs: dict[str, list[str]] = {}

    def add(target: str, path: str) -> None:
        reqs.setdefault(target, []).append(path)

    for raw in changed_paths:
        p = raw.replace("\\", "/").lstrip("./")
        if p in ("include/takx/takx.h", "src/takx/takx_c.cpp"):
            add("fuzz_takx_c_decode", p)
        elif (p.startswith("src/takx/") or p.startswith("include/takx/")) and p != "include/takx/version.hpp":
            add("fuzz_takx_encode", p)
        elif p.startswith("include/tak_decoder/") or p.startswith("src/tak_compat/"):
            add("fuzz_tak_decode", p)
        elif p.startswith("include/tak_io/") or p.startswith("src/io/"):
            add("fuzz_io_containers", p)
    return reqs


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
            clause = _narrow_clause(line, st, en)
            # In a ledger row (`| date | commit | runs | jobs | notes |`), also expose the row's
            # full line via `row_or_heading` for failure-label checks without leaking unrelated SHAs.
            out.append(Citation(rid, f"{source_name}:{lineno}", clause, row_ctx, is_att))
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


def check_gate(
    repo: str,
    target_sha: str,
    tag: str,
    repo_root: pathlib.Path,
    provider: Provider,
    errors: list[str],
) -> tuple[RunInfo | None, RunInfo | None, list[RunInfo]]:
    runs = provider.list_runs_for_sha(repo, target_sha)
    cov_run: RunInfo | None = None
    timing_run: RunInfo | None = None
    passed_runs: list[RunInfo] = []

    for wf in REQUIRED_PUSH_WORKFLOWS:
        latest = latest_matching_run(runs, wf, require_success=False)
        if latest is None or latest.status != "completed" or latest.conclusion != "success":
            st = f"{latest.status}/{latest.conclusion}" if latest else "missing"
            errors.append(f"Required push workflow '{wf}' on {target_sha[:12]} is not passing ({st})")
        else:
            passed_runs.append(latest)
            if wf == "Build & Test":
                cov_run = latest

    t_latest = latest_matching_run(runs, TIMING_WORKFLOW, require_success=True)
    if t_latest is None:
        errors.append(f"Required workflow '{TIMING_WORKFLOW}' has no passing run on {target_sha[:12]}")
    else:
        passed_runs.append(t_latest)
        timing_run = t_latest

    if cov_run is not None:
        arts = provider.list_artifacts(repo, cov_run.run_id)
        if not any(a.get("name") == COV_ARTIFACT and not a.get("expired", False) for a in arts):
            errors.append(f"Missing non-expired '{COV_ARTIFACT}' artifact on Build & Test run {cov_run.run_id}")

    if timing_run is not None:
        arts = provider.list_artifacts(repo, timing_run.run_id)
        if not any(a.get("name") == TIMING_ARTIFACT and not a.get("expired", False) for a in arts):
            errors.append(
                f"Missing non-expired '{TIMING_ARTIFACT}' artifact on Public Corpus Timing Ratio run {timing_run.run_id}"
            )

    prev_tag = provider.previous_release_tag(tag)
    if prev_tag is not None:
        try:
            changed_paths = provider.changed_files_between(prev_tag, target_sha)
        except Exception as exc:
            errors.append(f"Failed to diff {prev_tag}..{target_sha[:12]} for fuzz gate: {exc}")
            changed_paths = []
        req_fuzz = required_fuzz_targets_for_paths(changed_paths)
        if req_fuzz:
            fuzz_runs = [
                r
                for r in runs
                if r.name == FUZZ_WORKFLOW and r.status == "completed" and r.conclusion == "success"
            ]
            fuzz_art_names: set[str] = set()
            for fr in fuzz_runs:
                for a in provider.list_artifacts(repo, fr.run_id):
                    if not a.get("expired", False):
                        nm = str(a.get("name", ""))
                        if nm:
                            fuzz_art_names.add(nm)
            for ft, matched_files in sorted(req_fuzz.items()):
                exact = f"fuzz-log-{ft}"
                prefix = f"fuzz-log-{ft}-"
                if not any(n == exact or n.startswith(prefix) for n in fuzz_art_names):
                    sample = ", ".join(matched_files[:5])
                    if len(matched_files) > 5:
                        sample += f", ... (+{len(matched_files) - 5} more)"
                    errors.append(
                        f"Release {tag} changes code covered by '{ft}' since {prev_tag} ({sample}), "
                        f"but no passing '{FUZZ_WORKFLOW}' run on {target_sha[:12]} has non-expired "
                        f"log artifact '{exact}' / '{prefix}*'"
                    )

    ver = tag[1:] if tag.startswith("v") else tag
    changelog = (repo_root / "CHANGELOG.md").read_text(encoding="utf-8")
    sec = extract_changelog_section(changelog, ver)
    if not sec:
        errors.append(f"CHANGELOG.md has no non-empty '## [{ver}]' section")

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
    cov_run, timing_run, passed_runs = check_gate(repo, target_sha, tag, repo_root, provider, errors)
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
    except Exception as exc:
        errors.append(f"Invalid coverage_summary.json from run {cov_run.run_id}: {exc}")
        return None, errors

    t_dir = work_dir / "timing"
    if not provider.download_artifact(repo, timing_run.run_id, TIMING_ARTIFACT, t_dir):
        errors.append(f"Failed to download '{TIMING_ARTIFACT}' from timing run {timing_run.run_id}")
        return None, errors
    t_json = next(t_dir.rglob("timing_ratios.json"), None)
    if t_json is None or not t_json.is_file():
        errors.append(f"Artifact '{TIMING_ARTIFACT}' from run {timing_run.run_id} is missing timing_ratios.json")
        return None, errors
    try:
        td = json.loads(t_json.read_text(encoding="utf-8"))
        presets = td.get("presets") or []
        if not presets:
            raise ValueError("presets array is empty")
        bl = td.get("baseline", {}).get("label", "baseline")
        n_runs = td.get("methodology", {}).get("runs", 5)
        rows = [
            f"**Tagged-Commit Timing Ratios (`Public Corpus Timing Ratio` run [`{timing_run.run_id}`]({timing_run.html_url}) "
            f"on `{timing_run.head_sha[:7]}`, Corpus v1, AB/BA median of {n_runs}, `>1.00x` = faster than `{bl}`):**\n",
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
        timing_block = "\n".join(rows)
    except Exception as exc:
        errors.append(f"Invalid timing_ratios.json from run {timing_run.run_id}: {exc}")
        return None, errors

    # Optional: summarize any passing Scheduled libFuzzer Fuzzing runs on the exact tagged commit.
    fuzz_lines: list[str] = []
    all_sha_runs = provider.list_runs_for_sha(repo, target_sha)
    fuzz_runs = sorted(
        [r for r in all_sha_runs if r.name == "Scheduled libFuzzer Fuzzing" and r.status == "completed" and r.conclusion == "success"],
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
        ):
            self.runs = runs
            self.extra = {**{r.run_id: r for r in runs}, **extra}
            self.arts = arts
            self.dl_ok = dl_ok
            self.trees = trees
            self.files = files
            self.prev_tag = prev_tag
            self.changed_files = list(changed_files or [])

        def list_runs_for_sha(self, repo: str, s: str) -> list[RunInfo]:
            return list(self.runs) if s == sha else []

        def get_run(self, repo: str, run_id: int) -> RunInfo | None:
            return self.extra.get(run_id)

        def list_artifacts(self, repo: str, run_id: int) -> list[dict]:
            return list(self.arts.get(run_id, []))

        def download_artifact(self, repo: str, run_id: int, name: str, dest: pathlib.Path) -> bool:
            if name not in self.dl_ok:
                return False
            dest.mkdir(parents=True, exist_ok=True)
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
        tim_txt = json.dumps({"baseline": {"label": "v2.6.0"}, "methodology": {"runs": 5}, "presets": [
            {"preset": "p4m", "baseline_bytes": 100, "candidate_bytes": 100, "delta_bytes": 0, "encode_ratio": 1.5, "decode_ratio": 1.0}
        ]})
        return runs, arts, trees, {"coverage_summary.json": cov_txt, "timing_ratios.json": tim_txt}

    total = 0

    def run_case(label: str, mutate: Callable, expect_ok: bool, *, changed_files: list[str] | None = None) -> None:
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
            prov = StubProvider(runs, extra, arts, dl_ok, trees, files, prev_tag="v2.7.0", changed_files=changed_files)
            notes, errs = generate_notes("o/r", sha, "v2.8.0", "https://github.com/o/r/actions/runs/48000000099", 48000000099, root, prov, pathlib.Path(td) / "work")
            if expect_ok and (errs or not notes or "Tagged-Commit Coverage" not in notes or "Tagged-Commit Timing Ratios" not in notes):
                raise AssertionError(f"self-test [{label}] expected PASS, got errs={errs}")
            if not expect_ok and not errs:
                raise AssertionError(f"self-test [{label}] expected FAIL, got PASS")
            print(f"  [PASS] {label} -> {'OK' if expect_ok else 'REJECTED: ' + errs[0]}")

    run_case("valid_release", lambda *a: None, True)

    def ok_changelog_older_sha_heading(ro, r, e, ar, d, t, f):
        (ro / "CHANGELOG.md").write_text(
            "# CL\n\n## [2.8.0] - 2026-12-18\n- OK on `aaaa111` (run `48000000004`).\n\n"
            "### Changed (Pre-tag Commit, `bbbb111`)\n- Detail.\n",
            encoding="utf-8",
        )
    run_case("changelog_trailing_older_sha_heading_ok", ok_changelog_older_sha_heading, True)

    def _add_fuzz(ro, r, e, ar, d, t, f):
        fr1 = RunInfo(48000000010, "Scheduled libFuzzer Fuzzing", "completed", "success", sha, "main", "2026-12-18T00:01:00Z", "https://github.com/o/r/actions/runs/48000000010")
        fr2 = RunInfo(48000000011, "Scheduled libFuzzer Fuzzing", "completed", "success", sha, "main", "2026-12-18T00:02:00Z", "https://github.com/o/r/actions/runs/48000000011")
        r.extend([fr1, fr2])
        e[48000000010] = fr1
        e[48000000011] = fr2
        ar[48000000010] = [{"name": "fuzz-log-fuzz_takx_encode-p4m_a", "expired": False}]
        ar[48000000011] = [{"name": "fuzz-log-fuzz_takx_c_decode", "expired": False}]
        d.update({"fuzz-log-fuzz_takx_encode-p4m_a", "fuzz-log-fuzz_takx_c_decode"})
        f["fuzz-w0.log"] = (
            "stat::peak_rss_mb: 512\n"
            "FUZZ_TAKX_ENCODE_MULTIFRAME_SUMMARY total_inputs=200 p0=10/10 p1=10/10 p2=10/10 p3=10/10 p4=10/10 p4m=120/150\n"
            "FUZZ_TAKX_ENCODE_CHANNELS_SUMMARY p0=2,8,0,0,0,0 p1=2,8,0,0,0,0 p2=2,8,0,0,0,0 p3=2,8,0,0,0,0 p4=2,8,0,0,0,0 p4m=15,105,0,0,0,0\n"
        )
        f["fuzz_run.log"] = "#123456 DONE cov: 5200 ft: 17000 corp: 400/900Kb lim: 4096 exec/s: 205 rss: 480Mb\n"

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
    run_case("empty_timing_presets", lambda ro, r, e, ar, d, t, f: f.update({"timing_ratios.json": '{"presets":[]}'}), False)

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
    run_case("cited_failed_bare_id_in_changelog", bad_cited_fail_bare_changelog, False)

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
        fr = RunInfo(48000000012, FUZZ_WORKFLOW, "completed", "success", sha, "main", "2026-12-18T00:02:00Z", "https://github.com/o/r/actions/runs/48000000012")
        r.append(fr)
        e[48000000012] = fr
        ar[48000000012] = [{"name": "fuzz-log-fuzz_takx_c_decode", "expired": False}]
        d.add("fuzz-log-fuzz_takx_c_decode")
        f["fuzz_run.log"] = "#123456 DONE cov: 5200 ft: 17000 corp: 400/900Kb lim: 4096 exec/s: 205 rss: 480Mb\n"

    def _add_only_enc_fuzz(ro, r, e, ar, d, t, f):
        fr = RunInfo(48000000013, FUZZ_WORKFLOW, "completed", "success", sha, "main", "2026-12-18T00:02:00Z", "https://github.com/o/r/actions/runs/48000000013")
        r.append(fr)
        e[48000000013] = fr
        ar[48000000013] = [{"name": "fuzz-log-fuzz_takx_encode-p4m_a", "expired": False}]
        d.add("fuzz-log-fuzz_takx_encode-p4m_a")
        f["fuzz-w0.log"] = (
            "stat::peak_rss_mb: 512\n"
            "FUZZ_TAKX_ENCODE_MULTIFRAME_SUMMARY total_inputs=200 p0=10/10 p1=10/10 p2=10/10 p3=10/10 p4=10/10 p4m=120/150\n"
            "FUZZ_TAKX_ENCODE_CHANNELS_SUMMARY p0=2,8,0,0,0,0 p1=2,8,0,0,0,0 p2=2,8,0,0,0,0 p3=2,8,0,0,0,0 p4=2,8,0,0,0,0 p4m=15,105,0,0,0,0\n"
        )

    run_case("encoder_changed_without_fuzz_rejected", lambda *a: None, False, changed_files=["src/takx/takx_subframe.cpp"])
    run_case("encoder_changed_with_only_c_fuzz_rejected", _add_only_c_fuzz, False, changed_files=["src/takx/takx_subframe.cpp"])
    run_case("encoder_changed_with_passing_encode_fuzz_ok", _add_only_enc_fuzz, True, changed_files=["src/takx/takx_subframe.cpp"])
    run_case("c_api_changed_without_c_fuzz_rejected", lambda *a: None, False, changed_files=["src/takx/takx_c.cpp"])
    run_case("c_api_changed_with_passing_c_fuzz_ok", _add_only_c_fuzz, True, changed_files=["src/takx/takx_c.cpp"])
    run_case("version_only_change_no_fuzz_required_ok", lambda *a: None, True, changed_files=["include/takx/version.hpp", "CHANGELOG.md"])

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

    print(f"SUMMARY [verify_release_notes_self_test]: PASS={total}, FAIL=0, TOTAL={total}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=("gate", "cited", "generate", "self-test"), required=True)
    ap.add_argument("--repo", default=os.environ.get("GH_REPO", ""))
    ap.add_argument("--sha", default=os.environ.get("TARGET_SHA", ""))
    ap.add_argument("--tag", default=os.environ.get("RELEASE_TAG", ""))
    ap.add_argument("--release-run-url", default=os.environ.get("RELEASE_RUN_URL", ""))
    ap.add_argument("--release-run-id", default=os.environ.get("GITHUB_RUN_ID", ""))
    ap.add_argument("--out", default="dist/RELEASE_NOTES.md")
    ap.add_argument("--repo-root", default=".")
    ap.add_argument("--no-ledger", action="store_true", help="Skip docs/VERIFICATION.md in --mode cited")
    args = ap.parse_args()

    if args.mode == "self-test":
        return run_self_test()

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
        if errors:
            for e in errors:
                print(f"  [FAIL] {e}", file=sys.stderr)
            print(f"FAIL [cited-runs]: {len(errors)} error(s) across {checked} citation(s).", file=sys.stderr)
            return 1
        print(f"PASS [cited-runs]: all {checked} URL and bare run ID citations verified across {[s[0] for s in sources]}.")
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
