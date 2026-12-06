#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Conformance test suite for TAK-X (TKX2 / v2.1) and TKXC hybrid vectors.

Verifies every valid and invalid stream in `tests/conformance/manifest.json`
against the built `takc` binary without modifying the repository tree.
"""

from __future__ import annotations

import hashlib
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CONF_DIR = ROOT / "tests" / "conformance"
MANIFEST_PATH = CONF_DIR / "manifest.json"


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def resolve_takc() -> Path:
    env_bin = os.environ.get("TAKC_BIN")
    candidates: list[Path] = []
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
    raise FileNotFoundError("Could not locate built takc binary (set TAKC_BIN).")


def main() -> int:
    takc = resolve_takc()
    manifest = json.loads(MANIFEST_PATH.read_text(encoding="utf-8"))

    passed = 0
    failed = 0

    def check(label: str, cond: bool, detail: str = "") -> None:
        nonlocal passed, failed
        if cond:
            passed += 1
            print(f"  [PASS] {label}")
        else:
            failed += 1
            print(f"  [FAIL] {label}" + (f": {detail}" if detail else ""))

    with tempfile.TemporaryDirectory(prefix="takx_conformance_") as td:
        tmp = Path(td)

        for entry in manifest["valid"]:
            name = str(entry["name"])
            takx_path = CONF_DIR / str(entry["takx"])
            check(f"{name}: vector sha256", takx_path.is_file() and sha256_file(takx_path) == entry["takx_sha256"])

            # Verify mode (-t)
            p_ver = subprocess.run([str(takc), "-t", str(takx_path)], capture_output=True, text=True)
            check(f"{name}: verify (-t)", p_ver.returncode == 0, p_ver.stderr.strip())

            # Full lossless decode (-d)
            dec_wav = tmp / f"{name}.wav"
            p_dec = subprocess.run([str(takc), "-d", "-overwrite", str(takx_path), str(dec_wav)], capture_output=True, text=True)
            ok_dec = p_dec.returncode == 0 and dec_wav.is_file() and sha256_file(dec_wav) == entry["expected_wav_sha256"]
            check(f"{name}: bit-exact decode", ok_dec, p_dec.stderr.strip())

            if entry.get("hybrid"):
                corr_path = CONF_DIR / str(entry["takxc"])
                check(f"{name}: sidecar sha256", corr_path.is_file() and sha256_file(corr_path) == entry["takxc_sha256"])

                lossy_wav = tmp / f"{name}_lossy.wav"
                p_noc = subprocess.run(
                    [str(takc), "-d", "-noc", "-overwrite", str(takx_path), str(lossy_wav)],
                    capture_output=True,
                    text=True,
                )
                ok_noc = (
                    p_noc.returncode == 0
                    and lossy_wav.is_file()
                    and sha256_file(lossy_wav) == entry["expected_lossy_wav_sha256"]
                )
                check(f"{name}: standalone lossy (-noc)", ok_noc, p_noc.stderr.strip())

            if "seek_range" in entry:
                seek_wav = tmp / f"{name}_seek.wav"
                p_seek = subprocess.run(
                    [str(takc), "-d", f"--seek={entry['seek_range']}", "-overwrite", str(takx_path), str(seek_wav)],
                    capture_output=True,
                    text=True,
                )
                ok_seek = (
                    p_seek.returncode == 0
                    and seek_wav.is_file()
                    and sha256_bytes(seek_wav.read_bytes()[44:]) == entry["expected_seek_pcm_sha256"]
                )
                check(f"{name}: seek ({entry['seek_range']})", ok_seek, p_seek.stderr.strip())

        for entry in manifest["invalid"]:
            name = str(entry["name"])
            inv_path = CONF_DIR / str(entry["takx"])
            check(f"invalid/{name}: vector sha256", inv_path.is_file() and sha256_file(inv_path) == entry["takx_sha256"])

            p_ver = subprocess.run([str(takc), "-t", str(inv_path)], capture_output=True, text=True)
            check(f"invalid/{name}: rejected by -t", p_ver.returncode != 0, "unexpected exit 0")

            out_wav = tmp / f"inv_{name}.wav"
            p_dec = subprocess.run([str(takc), "-d", "-overwrite", str(inv_path), str(out_wav)], capture_output=True, text=True)
            check(f"invalid/{name}: rejected by -d", p_dec.returncode != 0, "unexpected exit 0")

    total = passed + failed
    print(f"SUMMARY [test_conformance]: PASS={passed}, FAIL={failed}, TOTAL={total}")
    return 0 if failed == 0 and total > 0 else 1


if __name__ == "__main__":
    sys.exit(main())
