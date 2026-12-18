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
3. Every GitHub Actions run ID cited in the generated release notes, the current
   version's `CHANGELOG.md` section, and `README.md` (`actions/runs/<id>`) must
   have succeeded on a commit whose git tree equals the commit described beside it
   (or `TARGET_SHA` / tag `vX.Y.Z` when no other commit/tag is named).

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
COV_ARTIFACT = "llvm-cov-report"
TIMING_ARTIFACT = "public-corpus-timing-ratio-v1"

RUN_URL_RE = re.compile(r"https://github\.com/[^/\s)]+/[^/\s)]+/actions/runs/(\d+)")
BARE_RUN_RE = re.compile(r"\brun\s+[`]?(\d{9,13})[`]?")
PAREN_RUN_RE = re.compile(r"\(`?(\d{10,13})`?\)")
HEX_SHA_RE = re.compile(r"\b([0-9a-f]{7,40})\b")
TAG_REF_RE = re.compile(r"\b(v\d+\.\d+\.\d+)\b")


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


class Provider:
    """Abstraction over `gh api`, `gh run download`, and `git` for unit self-testing."""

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


class LiveProvider(Provider):
    def __init__(self, repo_root: pathlib.Path) -> None:
        self.repo_root = repo_root
        self._run_cache: dict[int, RunInfo | None] = {}
        self._tree_cache: dict[str, str | None] = {}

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
        val = proc.stdout.strip() if proc.returncode == 0 else None
        self._tree_cache[ref] = val
        return val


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


def extract_run_citations(
    text: str, *, source_name: str, include_bare: bool
) -> list[tuple[int, str, str]]:
    """Return list of `(run_id, source_label, context_clause)`."""
    out: list[tuple[int, str, str]] = []
    seen_pos: set[tuple[int, int]] = set()
    for lineno, line in enumerate(text.splitlines(), start=1):
        # Split into clauses on ';' or '. ' so each run inherits only its own clause's commit ref.
        matches: list[tuple[int, int, int]] = []
        for m in RUN_URL_RE.finditer(line):
            matches.append((m.start(), m.end(), int(m.group(1))))
        if include_bare:
            for rx in (BARE_RUN_RE, PAREN_RUN_RE):
                for m in rx.finditer(line):
                    matches.append((m.start(1), m.end(1), int(m.group(1))))
        for st, en, rid in sorted(matches):
            if (lineno, rid) in seen_pos:
                continue
            seen_pos.add((lineno, rid))
            # Extract narrow clause around the match (bounded by ';', '. ', or line edges).
            left = max(line.rfind(";", 0, st), line.rfind(". ", 0, st))
            left = 0 if left < 0 else left + 1
            r_semi = line.find(";", en)
            r_dot = line.find(". ", en)
            right_cands = [x for x in (r_semi, r_dot) if x >= 0]
            right = min(right_cands) if right_cands else len(line)
            clause = line[left:right].strip()
            out.append((rid, f"{source_name}:{lineno}", clause))
    return out


def infer_expected_refs(
    clause: str, current_tag: str, provider: Provider
) -> list[str]:
    """Find explicit commit SHAs or version tags in `clause` (ignoring 64-char SHA-256 hashes)."""
    refs: list[str] = []
    # Strip full 64-hex SHA-256 digests so they are never mistaken for commit SHAs.
    cleaned = re.sub(r"\b[0-9a-f]{41,}\b", "", clause)
    # Strip `actions/runs/<id>` and 9+-digit numeric run IDs (keep 7-8 digit all-digit commit SHAs like `7544181`).
    cleaned = re.sub(r"actions/runs/\d+", "", cleaned)
    cleaned = re.sub(r"\b\d{9,}\b", "", cleaned)
    for m in HEX_SHA_RE.finditer(cleaned):
        tok = m.group(1)
        if provider.is_valid_commit_ref(tok):
            if tok not in refs:
                refs.append(tok)
    for m in TAG_REF_RE.finditer(cleaned):
        tag = m.group(1)
        if tag != current_tag and provider.is_valid_commit_ref(tag):
            if tag not in refs:
                refs.append(tag)
    return refs


def verify_cited_runs(
    repo: str,
    target_sha: str,
    current_tag: str,
    current_release_run_id: int | None,
    sources: list[tuple[str, str, bool]],
    provider: Provider,
    errors: list[str],
) -> int:
    target_tree = provider.tree_for_ref(target_sha)
    if target_tree is None:
        errors.append(f"Cannot resolve git tree for TARGET_SHA {target_sha}")
        return 0

    checked = 0
    for src_name, text, include_bare in sources:
        for rid, loc, clause in extract_run_citations(text, source_name=src_name, include_bare=include_bare):
            if current_release_run_id is not None and rid == current_release_run_id:
                continue  # The in-progress Release workflow publishing this very release.
            checked += 1
            info = provider.get_run(repo, rid)
            if info is None:
                errors.append(f"{loc}: cited run {rid} could not be fetched from GitHub API")
                continue
            if info.status != "completed" or info.conclusion != "success":
                errors.append(
                    f"{loc}: cited run {rid} ({info.name}) did not succeed "
                    f"(status={info.status}, conclusion={info.conclusion})"
                )
                continue
            run_tree = provider.tree_for_ref(info.head_sha)
            if run_tree is None:
                errors.append(f"{loc}: cited run {rid} head_sha {info.head_sha} has no resolvable git tree")
                continue
            explicit_refs = infer_expected_refs(clause, current_tag, provider)
            if explicit_refs:
                matched = any(provider.tree_for_ref(ref) == run_tree for ref in explicit_refs)
                if not matched:
                    errors.append(
                        f"{loc}: cited run {rid} ran on {info.head_sha[:12]} (tree {run_tree[:12]}), "
                        f"which matches none of the refs {explicit_refs} named in its clause"
                    )
            else:
                if run_tree != target_tree:
                    errors.append(
                        f"{loc}: cited run {rid} ran on {info.head_sha[:12]} (tree {run_tree[:12]}), "
                        f"expected TARGET_SHA {target_sha[:12]} (tree {target_tree[:12]}) — cite the exact commit "
                        f"SHA beside historical runs"
                    )
    return checked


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

    ver = tag[1:] if tag.startswith("v") else tag
    changelog = (repo_root / "CHANGELOG.md").read_text(encoding="utf-8")
    sec = extract_changelog_section(changelog, ver)
    if not sec:
        errors.append(f"CHANGELOG.md has no non-empty '## [{ver}]' section")

    readme = (repo_root / "README.md").read_text(encoding="utf-8")
    verify_cited_runs(
        repo=repo,
        target_sha=target_sha,
        current_tag=tag,
        current_release_run_id=None,
        sources=[
            (f"CHANGELOG.md[{ver}]", sec, True),
            ("README.md", readme, False),
        ],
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

    ver = tag[1:] if tag.startswith("v") else tag
    body = extract_changelog_section((repo_root / "CHANGELOG.md").read_text(encoding="utf-8"), ver)
    ci_lines = [f"- **{r.name}**: {r.html_url}" for r in passed_runs]
    body += f"\n\n---\n\n**Verified CI Runs (`{target_sha[:7]}`):**\n" + "\n".join(ci_lines)
    body += f"\n- **Release**: {release_run_url}"
    body += "\n\n" + cov_line
    body += "\n\n" + timing_block
    body += (
        "\n\n**LGPL-2.1 §6 source notice**: Complete corresponding source code and build instructions "
        f"for the statically linked `takc` binary are published in this repository at tag `{tag}` "
        "(see `NOTICE` and `LICENSE-LGPL-2.1`).\n"
    )

    readme = (repo_root / "README.md").read_text(encoding="utf-8")
    verify_cited_runs(
        repo=repo,
        target_sha=target_sha,
        current_tag=tag,
        current_release_run_id=release_run_id,
        sources=[
            ("RELEASE_NOTES.md", body, True),
            ("README.md", readme, False),
        ],
        provider=provider,
        errors=errors,
    )
    if errors:
        return None, errors
    return body, []


def run_self_test() -> int:
    """Prove every missing-figure, failed-run, and mismatched-tree condition fails."""
    sha = "aaaa111122223333444455556666777788889999"
    old_sha = "bbbb111122223333444455556666777788889999"
    tree_a = "1111111111111111111111111111111111111111"
    tree_b = "2222222222222222222222222222222222222222"

    class StubProvider(Provider):
        def __init__(self, runs: list[RunInfo], extra: dict[int, RunInfo], arts: dict[int, list[dict]], dl_ok: set[str], trees: dict[str, str], files: dict[str, str]):
            self.runs = runs
            self.extra = {**{r.run_id: r for r in runs}, **extra}
            self.arts = arts
            self.dl_ok = dl_ok
            self.trees = trees
            self.files = files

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
                if (name == COV_ARTIFACT and "coverage" in fn) or (name == TIMING_ARTIFACT and "timing" in fn):
                    (dest / fn).write_text(content, encoding="utf-8")
            return True

        def tree_for_ref(self, ref: str) -> str | None:
            return self.trees.get(ref)

    def make_base():
        runs = [
            RunInfo(1000000001, "Build & Test", "completed", "success", sha, "main", "2026-12-18T01:00:00Z", "https://github.com/o/r/actions/runs/1000000001"),
            RunInfo(1000000002, "TAK 2.3.3 Reference Compatibility", "completed", "success", sha, "main", "2026-12-18T01:00:00Z", "https://github.com/o/r/actions/runs/1000000002"),
            RunInfo(1000000003, "CodeQL", "completed", "success", sha, "main", "2026-12-18T01:00:00Z", "https://github.com/o/r/actions/runs/1000000003"),
            RunInfo(1000000004, "Public Corpus Benchmark", "completed", "success", sha, "main", "2026-12-18T01:00:00Z", "https://github.com/o/r/actions/runs/1000000004"),
            RunInfo(1000000005, "Public Corpus Timing Ratio", "completed", "success", sha, "main", "2026-12-18T01:00:00Z", "https://github.com/o/r/actions/runs/1000000005"),
        ]
        arts = {
            1000000001: [{"name": COV_ARTIFACT, "expired": False}],
            1000000005: [{"name": TIMING_ARTIFACT, "expired": False}],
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

    def run_case(label: str, mutate: Callable, expect_ok: bool) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td) / "repo"
            root.mkdir()
            (root / "CHANGELOG.md").write_text("# CL\n\n## [2.7.0] - 2026-12-18\n- OK on `aaaa111` (run `1000000004`).\n", encoding="utf-8")
            (root / "README.md").write_text("Bench ([1000000004](https://github.com/o/r/actions/runs/1000000004) on `aaaa111`).\n", encoding="utf-8")
            runs, arts, trees, files = make_base()
            extra: dict[int, RunInfo] = {}
            dl_ok = {COV_ARTIFACT, TIMING_ARTIFACT}
            mutate(root, runs, extra, arts, dl_ok, trees, files)
            prov = StubProvider(runs, extra, arts, dl_ok, trees, files)
            notes, errs = generate_notes("o/r", sha, "v2.7.0", "https://github.com/o/r/actions/runs/1000000099", 1000000099, root, prov, pathlib.Path(td) / "work")
            if expect_ok and (errs or not notes or "Tagged-Commit Coverage" not in notes or "Tagged-Commit Timing Ratios" not in notes):
                raise AssertionError(f"self-test [{label}] expected PASS, got errs={errs}")
            if not expect_ok and not errs:
                raise AssertionError(f"self-test [{label}] expected FAIL, got PASS")
            print(f"  [PASS] {label} -> {'OK' if expect_ok else 'REJECTED: ' + errs[0]}")

    run_case("valid_release", lambda *a: None, True)
    run_case("missing_timing_run", lambda ro, r, e, ar, d, t, f: r.pop(), False)
    run_case("missing_bench_run", lambda ro, r, e, ar, d, t, f: r.pop(3), False)
    run_case("failed_build_run", lambda ro, r, e, ar, d, t, f: setattr(r[0], "conclusion", "failure"), False)
    run_case("missing_cov_artifact", lambda ro, r, e, ar, d, t, f: ar[1000000001].clear(), False)
    run_case("expired_timing_artifact", lambda ro, r, e, ar, d, t, f: ar[1000000005][0].update({"expired": True}), False)
    run_case("cov_download_failure", lambda ro, r, e, ar, d, t, f: d.remove(COV_ARTIFACT), False)
    run_case("empty_timing_presets", lambda ro, r, e, ar, d, t, f: f.update({"timing_ratios.json": '{"presets":[]}'}), False)
    def bad_cited_fail(ro, r, e, ar, d, t, f):
        e[1000000055] = RunInfo(1000000055, "Bench", "completed", "failure", sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/1000000055")
        (ro / "README.md").write_text("Bench ([1000000055](https://github.com/o/r/actions/runs/1000000055) on `aaaa111`).\n", encoding="utf-8")
    run_case("cited_failed_run_in_readme", bad_cited_fail, False)
    def bad_cited_tree(ro, r, e, ar, d, t, f):
        e[1000000066] = RunInfo(1000000066, "Bench", "completed", "success", old_sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/1000000066")
        (ro / "README.md").write_text("Bench ([1000000066](https://github.com/o/r/actions/runs/1000000066) on `aaaa111`).\n", encoding="utf-8")
    run_case("cited_mismatched_tree", bad_cited_tree, False)
    def ok_cited_old_tree(ro, r, e, ar, d, t, f):
        e[1000000077] = RunInfo(1000000077, "Bench", "completed", "success", old_sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/1000000077")
        (ro / "README.md").write_text("Old bench ([1000000077](https://github.com/o/r/actions/runs/1000000077) on `bbbb111`).\n", encoding="utf-8")
    run_case("cited_matching_historical_tree", ok_cited_old_tree, True)
    def ok_all_digit_sha(ro, r, e, ar, d, t, f):
        dig_sha = "75441815e9720000000000000000000000000000"
        t[dig_sha] = tree_b
        t["7544181"] = tree_b
        e[1000000088] = RunInfo(1000000088, "Fuzz", "completed", "success", dig_sha, "main", "2026-12-18T00:00:00Z", "https://github.com/o/r/actions/runs/1000000088")
        (ro / "README.md").write_text("Fuzz ([1000000088](https://github.com/o/r/actions/runs/1000000088) on `7544181`).\n", encoding="utf-8")
    run_case("cited_all_digit_sha_prefix", ok_all_digit_sha, True)
    print("SUMMARY [verify_release_notes_self_test]: PASS=12, FAIL=0, TOTAL=12")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=("gate", "generate", "self-test"), required=True)
    ap.add_argument("--repo", default=os.environ.get("GH_REPO", ""))
    ap.add_argument("--sha", default=os.environ.get("TARGET_SHA", ""))
    ap.add_argument("--tag", default=os.environ.get("RELEASE_TAG", ""))
    ap.add_argument("--release-run-url", default=os.environ.get("RELEASE_RUN_URL", ""))
    ap.add_argument("--release-run-id", default=os.environ.get("GITHUB_RUN_ID", ""))
    ap.add_argument("--out", default="dist/RELEASE_NOTES.md")
    ap.add_argument("--repo-root", default=".")
    args = ap.parse_args()

    if args.mode == "self-test":
        return run_self_test()

    if not args.repo or not args.sha or not args.tag:
        print("ERROR: --repo, --sha, and --tag are required", file=sys.stderr)
        return 2

    root = pathlib.Path(args.repo_root).resolve()
    prov = LiveProvider(root)
    rid = int(args.release_run_id) if str(args.release_run_id).isdigit() else None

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
