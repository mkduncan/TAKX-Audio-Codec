#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Pure-stdlib PEP 427 wheel builder for the MIT-licensed TAK-X Python ctypes binding."""

from __future__ import annotations

import argparse
import base64
import csv
import hashlib
import io
from pathlib import Path
import platform
import re
import sys
import tempfile
import zipfile

FORBIDDEN_SUBSTRINGS = ("lgpl", "takdec", "takenc")
VERSION_RE = re.compile(r'#define\s+TAKX_VERSION_STRING\s+"([^"]+)"')
TAG_RE = re.compile(r"^[a-z0-9_]+$")


def read_takx_version(repo_root: Path) -> str:
    ver_hpp = repo_root / "include" / "takx" / "version.hpp"
    text = ver_hpp.read_text(encoding="utf-8")
    m = VERSION_RE.search(text)
    if not m:
        raise ValueError(f"Could not parse TAKX_VERSION_STRING from {ver_hpp}")
    return m.group(1)


def detect_platform_tag() -> str:
    sys_name = sys.platform
    machine = platform.machine().lower()
    if sys_name.startswith("linux"):
        if machine in ("x86_64", "amd64"):
            return "linux_x86_64"
        if machine in ("aarch64", "arm64"):
            return "linux_aarch64"
        raise ValueError(f"Unsupported Linux architecture for wheel tag: {machine}")
    if sys_name.startswith("win"):
        if machine in ("amd64", "x86_64"):
            return "win_amd64"
        if machine in ("x86", "i386", "i686"):
            return "win32"
        raise ValueError(f"Unsupported Windows architecture for wheel tag: {machine}")
    if sys_name == "darwin":
        mac_ver = platform.mac_ver()[0]
        if not mac_ver:
            raise ValueError("Could not determine macOS version for wheel tag")
        major = mac_ver.split(".")[0]
        if machine in ("arm64", "aarch64"):
            return f"macosx_{major}_0_arm64"
        if machine in ("x86_64", "amd64"):
            return f"macosx_{major}_0_x86_64"
        raise ValueError(f"Unsupported macOS architecture for wheel tag: {machine}")
    raise ValueError(f"Unsupported platform for wheel tag: {sys_name} ({machine})")


def canonical_soname(platform_tag: str) -> str:
    if platform_tag.startswith("win"):
        return "takx.dll"
    if platform_tag.startswith("macosx"):
        return "libtakx.1.dylib"
    return "libtakx.so.1"


def _record_digest(data: bytes) -> tuple[str, str]:
    h = hashlib.sha256(data).digest()
    b64 = base64.urlsafe_b64encode(h).rstrip(b"=").decode("ascii")
    return f"sha256={b64}", str(len(data))


def _zip_info(arcname: str, mode: int = 0o644) -> zipfile.ZipInfo:
    zi = zipfile.ZipInfo(arcname, date_time=(2026, 1, 1, 0, 0, 0))
    zi.compress_type = zipfile.ZIP_DEFLATED
    zi.create_system = 3  # Unix permissions preserved across pip installers
    zi.external_attr = (0o100000 | mode) << 16
    return zi


def _check_mit_purity(arcname: str) -> None:
    low = arcname.lower()
    for bad in FORBIDDEN_SUBSTRINGS:
        if bad in low:
            raise ValueError(f"MIT purity violation: forbidden entry name in wheel: {arcname}")


def verify_wheel(whl_path: Path) -> int:
    if not whl_path.is_file():
        raise FileNotFoundError(f"Wheel not found: {whl_path}")
    with zipfile.ZipFile(whl_path, "r") as zf:
        names = zf.namelist()
        for name in names:
            _check_mit_purity(name)
        record_names = [n for n in names if n.endswith(".dist-info/RECORD")]
        if len(record_names) != 1:
            raise ValueError(f"Expected exactly 1 dist-info/RECORD, found {record_names}")
        record_name = record_names[0]
        dist_info = record_name.rsplit("/", 1)[0]
        wheel_name = f"{dist_info}/WHEEL"
        meta_name = f"{dist_info}/METADATA"
        for req in (wheel_name, meta_name, f"{dist_info}/licenses/LICENSE", f"{dist_info}/licenses/NOTICE"):
            if req not in names:
                raise ValueError(f"Wheel missing required entry: {req}")

        rows = list(csv.reader(io.StringIO(zf.read(record_name).decode("utf-8"))))
        recorded: dict[str, tuple[str, str]] = {}
        for row in rows:
            if len(row) != 3:
                raise ValueError(f"Malformed RECORD row: {row!r}")
            recorded[row[0]] = (row[1], row[2])
        if set(recorded.keys()) != set(names):
            raise ValueError(
                f"RECORD entries mismatch archive members: missing={set(names) - set(recorded.keys())}, "
                f"extra={set(recorded.keys()) - set(names)}"
            )
        for name in names:
            rec_hash, rec_size = recorded[name]
            if name == record_name:
                if rec_hash != "" or rec_size != "":
                    raise ValueError(f"RECORD self-entry must have blank hash/size, got {rec_hash!r}, {rec_size!r}")
                continue
            data = zf.read(name)
            exp_hash, exp_size = _record_digest(data)
            if rec_hash != exp_hash or rec_size != exp_size:
                raise ValueError(
                    f"RECORD mismatch for {name}: expected {exp_hash}/{exp_size}, got {rec_hash}/{rec_size}"
                )
        return len(names)


def build_wheel(repo_root: Path, lib_path: Path, out_dir: Path, platform_tag: str) -> Path:
    if not platform_tag or not TAG_RE.match(platform_tag):
        raise ValueError(f"Invalid platform tag: {platform_tag!r}")
    resolved_lib = lib_path.resolve()
    if not resolved_lib.is_file():
        raise FileNotFoundError(f"Shared library not found: {lib_path}")
    lib_bytes = resolved_lib.read_bytes()
    if not lib_bytes:
        raise ValueError(f"Shared library is empty: {lib_path}")

    version = read_takx_version(repo_root)
    dist_info = f"takx-{version}.dist-info"
    soname = canonical_soname(platform_tag)
    whl_name = f"takx-{version}-py3-none-{platform_tag}.whl"
    out_dir.mkdir(parents=True, exist_ok=True)
    whl_path = out_dir / whl_name

    init_py = (repo_root / "bindings" / "python" / "takx" / "__init__.py").read_bytes()
    readme_md = (repo_root / "bindings" / "python" / "README.md").read_text(encoding="utf-8")
    license_bytes = (repo_root / "LICENSE").read_bytes()
    notice_bytes = (repo_root / "NOTICE").read_bytes()

    metadata = (
        "Metadata-Version: 2.1\n"
        "Name: takx\n"
        f"Version: {version}\n"
        "Summary: Thin ctypes binding for the MIT-licensed TAK-X lossless audio codec C11 API\n"
        "License: MIT\n"
        "Requires-Python: >=3.10\n"
        "Description-Content-Type: text/markdown\n"
        "\n"
        f"{readme_md}"
    ).encode("utf-8")
    wheel_meta = (
        "Wheel-Version: 1.0\n"
        "Generator: takx-build-wheel\n"
        "Root-Is-Purelib: false\n"
        f"Tag: py3-none-{platform_tag}\n"
    ).encode("utf-8")

    members: list[tuple[str, bytes, int]] = [
        ("takx/__init__.py", init_py, 0o644),
        (f"takx/_lib/{soname}", lib_bytes, 0o755),
        (f"{dist_info}/METADATA", metadata, 0o644),
        (f"{dist_info}/WHEEL", wheel_meta, 0o644),
        (f"{dist_info}/licenses/LICENSE", license_bytes, 0o644),
        (f"{dist_info}/licenses/NOTICE", notice_bytes, 0o644),
    ]

    record_lines: list[list[str]] = []
    for arcname, data, _mode in members:
        _check_mit_purity(arcname)
        digest, size_str = _record_digest(data)
        record_lines.append([arcname, digest, size_str])
    record_name = f"{dist_info}/RECORD"
    record_lines.append([record_name, "", ""])

    rec_buf = io.StringIO(newline="")
    writer = csv.writer(rec_buf, lineterminator="\n")
    writer.writerows(record_lines)
    record_bytes = rec_buf.getvalue().encode("utf-8")

    with zipfile.ZipFile(whl_path, "w") as zf:
        for arcname, data, mode in members:
            zf.writestr(_zip_info(arcname, mode), data)
        zf.writestr(_zip_info(record_name, 0o644), record_bytes)

    verify_wheel(whl_path)
    return whl_path


def run_self_test(repo_root: Path) -> int:
    checks = 0
    with tempfile.TemporaryDirectory(prefix="takx_whl_selftest_") as td:
        tmp = Path(td)
        dummy_lib = tmp / "real_libtakx.so.1.1.0"
        dummy_payload = b"\x7fELFdummy-takx-shared-library-bytes"
        dummy_lib.write_bytes(dummy_payload)
        out_dir = tmp / "out"

        # 1. Valid wheel build + RECORD verification + MIT purity
        whl = build_wheel(repo_root, dummy_lib, out_dir, "linux_x86_64")
        count = verify_wheel(whl)
        assert count == 7, f"expected 7 entries, got {count}"
        with zipfile.ZipFile(whl, "r") as zf:
            assert zf.read("takx/_lib/libtakx.so.1") == dummy_payload
            assert "Root-Is-Purelib: false" in zf.read(
                next(n for n in zf.namelist() if n.endswith(".dist-info/WHEEL"))
            ).decode("utf-8")
        print("  [PASS] valid_wheel_build_and_verify")
        checks += 1

        # 2. Symlinked library embeds real binary bytes (or fallback copy check if OS denies symlink)
        sym = tmp / "libtakx.so.1"
        try:
            sym.symlink_to(dummy_lib)
            lib_in = sym
            mode_note = "symlink"
        except OSError:
            lib_in = dummy_lib
            mode_note = "direct (OS symlink restricted)"
        whl_sym = build_wheel(repo_root, lib_in, tmp / "out_sym", "win_amd64")
        with zipfile.ZipFile(whl_sym, "r") as zf:
            assert zf.read("takx/_lib/takx.dll") == dummy_payload
        print(f"  [PASS] symlink_resolution_embeds_bytes ({mode_note})")
        checks += 1

        # 3. Missing library input rejected
        try:
            build_wheel(repo_root, tmp / "does_not_exist.so", tmp / "out_miss", "linux_x86_64")
            raise AssertionError("expected FileNotFoundError for missing library")
        except FileNotFoundError:
            print("  [PASS] missing_library_rejected")
            checks += 1

        # 4. Invalid / empty platform tag rejected
        for bad_tag in ("", "bad-tag!", "LINUX/x64"):
            try:
                build_wheel(repo_root, dummy_lib, tmp / "out_bad", bad_tag)
                raise AssertionError(f"expected ValueError for bad tag {bad_tag!r}")
            except ValueError:
                pass
        print("  [PASS] invalid_platform_tag_rejected")
        checks += 1

        # 5. Tampered RECORD / content rejected
        tampered = tmp / "tampered.whl"
        with zipfile.ZipFile(whl, "r") as src, zipfile.ZipFile(tampered, "w") as dst:
            for item in src.infolist():
                data = src.read(item.filename)
                if item.filename == "takx/_lib/libtakx.so.1":
                    data = data + b"X"
                dst.writestr(item, data)
        try:
            verify_wheel(tampered)
            raise AssertionError("expected ValueError for tampered wheel")
        except ValueError:
            print("  [PASS] tampered_record_rejected")
            checks += 1

        # 6. MIT purity rejects forbidden entry names
        dirty = tmp / "dirty.whl"
        with zipfile.ZipFile(whl, "r") as src, zipfile.ZipFile(dirty, "w") as dst:
            for item in src.infolist():
                dst.writestr(item, src.read(item.filename))
            dst.writestr("takx/_lib/libtakdec_core.a", b"bad")
        try:
            verify_wheel(dirty)
            raise AssertionError("expected ValueError for LGPL/takdec entry")
        except ValueError:
            print("  [PASS] mit_purity_rejected_forbidden_entry")
            checks += 1

    print(f"PASS [build_wheel self-test]: {checks}/{checks} checks passed")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--lib", type=Path, help="Path to built shared library (libtakx.so.1 / libtakx.1.dylib / takx.dll)")
    ap.add_argument("--out-dir", type=Path, default=Path("dist/wheels"), help="Output directory for .whl")
    ap.add_argument("--platform-tag", default="auto", help="PEP 427 platform tag or 'auto'")
    ap.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parent.parent)
    ap.add_argument("--self-test", action="store_true", help="Run self-tests and exit")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test(args.repo_root.resolve())
    if args.lib is None:
        ap.error("--lib is required unless --self-test is passed")
    tag = detect_platform_tag() if args.platform_tag == "auto" else args.platform_tag
    whl_path = build_wheel(args.repo_root.resolve(), args.lib, args.out_dir, tag)
    print(f"PASS [build_wheel]: built and verified {whl_path} ({whl_path.stat().st_size:,} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
