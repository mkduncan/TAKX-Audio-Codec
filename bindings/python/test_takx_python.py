#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Verifies the Python ctypes binding against takc across all committed conformance vectors."""

from __future__ import annotations

import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parent.parent.parent
FROM_WHEEL = "--from-wheel" in sys.argv[1:]
if FROM_WHEEL:
    binding_dir = Path(__file__).resolve().parent
    sys.path = [p for p in sys.path if p != "" and Path(p).resolve() != binding_dir]
else:
    sys.path.insert(0, str(Path(__file__).resolve().parent))

import takx  # noqa: E402


def extract_wav_pcm(wav_bytes: bytes) -> bytes:
    if len(wav_bytes) < 12 or wav_bytes[:4] not in (b"RIFF", b"RF64") or wav_bytes[8:12] != b"WAVE":
        raise ValueError("Not a RIFF/RF64 WAVE file")
    is_rf64 = wav_bytes[:4] == b"RF64"
    ds64_data_size = 0
    off = 12
    while off + 8 <= len(wav_bytes):
        cid = wav_bytes[off : off + 4]
        csz = struct.unpack_from("<I", wav_bytes, off + 4)[0]
        off += 8
        if cid == b"ds64" and csz >= 16:
            ds64_data_size = struct.unpack_from("<Q", wav_bytes, off + 8)[0]
        elif cid == b"data":
            real_sz = ds64_data_size if (is_rf64 and csz == 0xFFFFFFFF) else csz
            return wav_bytes[off : off + real_sz]
        off += csz + (csz & 1)
    raise ValueError("WAV missing data chunk")


def main() -> int:
    takc_bin = os.environ.get("TAKC_BIN")
    lib_path = os.environ.get("TAKX_LIBRARY")
    if not takc_bin or not Path(takc_bin).is_file():
        print(f"ERROR: TAKC_BIN not set or missing: {takc_bin!r}", file=sys.stderr)
        return 2
    if FROM_WHEEL:
        if lib_path:
            print(f"ERROR: TAKX_LIBRARY must be unset in --from-wheel mode (got {lib_path!r})", file=sys.stderr)
            return 2
        pkg_file = Path(takx.__file__).resolve()
        prefix_dir = Path(sys.prefix).resolve()
        if not pkg_file.is_relative_to(prefix_dir) or pkg_file.is_relative_to((ROOT / "bindings").resolve()):
            print(f"ERROR: takx did not import from clean venv {prefix_dir}: {pkg_file}", file=sys.stderr)
            return 2
        loaded = takx.loaded_library_path()
        if not loaded:
            print("ERROR: loaded_library_path() returned empty", file=sys.stderr)
            return 2
        loaded_p = Path(loaded).resolve()
        expected_dir = pkg_file.parent / "_lib"
        if loaded_p.parent != expected_dir or not loaded_p.is_file():
            print(f"ERROR: wheel did not load bundled library from {expected_dir}: {loaded_p}", file=sys.stderr)
            return 2
        lib_display = str(loaded_p)
    else:
        if not lib_path or not Path(lib_path).is_file():
            print(f"ERROR: TAKX_LIBRARY not set or missing: {lib_path!r}", file=sys.stderr)
            return 2
        lib_display = lib_path

    api_ver = takx.c_api_version()
    lib_ver = takx.library_version()
    assert api_ver >= (1, 1, 0), f"Unexpected C API version: {api_ver}"
    mode = "wheel" if FROM_WHEEL else "TAKX_LIBRARY"
    print(f"Loaded libtakx via {mode} from {lib_display} (API v{api_ver[0]}.{api_ver[1]}.{api_ver[2]}, lib {lib_ver})")

    vectors = sorted(
        list((ROOT / "tests" / "conformance" / "vectors").glob("*.takx"))
        + list((ROOT / "tests" / "conformance" / "v2_1_1" / "vectors").glob("*.takx"))
    )
    assert len(vectors) == 35, f"Expected 35 conformance .takx vectors, found {len(vectors)}"

    passed = 0
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        for vec in vectors:
            out_wav = tmp / f"{vec.stem}.wav"
            r = subprocess.run(
                [takc_bin, "-d", "-noc", "-overwrite", str(vec), str(out_wav)],
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                errors="replace",
            )
            if r.returncode != 0:
                raise AssertionError(f"takc failed on {vec.name}: {r.stdout}")
            ref_pcm = extract_wav_pcm(out_wav.read_bytes())

            info, py_pcm = takx.decode_file(vec)
            if py_pcm != ref_pcm:
                raise AssertionError(
                    f"PCM mismatch on {vec.name}: python {len(py_pcm)} B vs takc {len(ref_pcm)} B"
                )
            assert len(py_pcm) == info.total_samples * info.bytes_per_frame, f"length mismatch on {vec.name}"
            passed += 1

        # Verify seek + encode + tags + rewrite_tags through ctypes binding
        sample_vec = ROOT / "tests" / "conformance" / "vectors" / "feat_decorr_1_5_6_7_postfir.takx"
        info, full_pcm = takx.decode_file(sample_vec)
        mid = info.total_samples // 2
        with takx.Decoder(sample_vec) as dec:
            dec.seek(mid)
            tail = dec.read_all()
        assert tail == full_pcm[mid * info.bytes_per_frame :], "seek PCM mismatch"
        passed += 1

        enc_path = tmp / "py_enc.takx"
        with takx.Encoder(
            enc_path,
            sample_format=info.sample_format,
            channels=info.channels,
            sample_rate=info.sample_rate,
            channel_mask=info.channel_mask,
            total_samples=info.total_samples,
            preset=2,
            threads=1,
        ) as enc:
            enc.add_tag("TITLE", "Python Roundtrip")
            enc.add_tag("ARTIST", "TAK-X")
            enc.write_frames(full_pcm)

        with takx.Decoder(enc_path) as dec:
            assert dec.tags == {"ARTIST": "TAK-X", "TITLE": "Python Roundtrip"}, dec.tags
            assert dec.read_all() == full_pcm
        passed += 1

        rw_path = tmp / "py_rw.takx"
        takx.rewrite_tags(enc_path, rw_path, {"TITLE": "Updated", "COMMENT": "a=b"})
        with takx.Decoder(rw_path) as dec:
            assert dec.tags == {"COMMENT": "a=b", "TITLE": "Updated"}, dec.tags
            assert dec.read_all() == full_pcm
            assert dec.trailing_bytes == 0
        passed += 1

        # Tags with several values are written, read, and kept when another tag changes
        several = {"ARTIST": "One\0Two\0Three", "LYRICS": "\n".join(f"Line {i}" for i in range(100)), "TITLE": "Old"}
        many_path = tmp / "py_many.takx"
        with takx.Encoder(
            many_path, sample_format=info.sample_format, channels=info.channels, sample_rate=info.sample_rate, preset=0
        ) as enc:
            for key, value in several.items():
                enc.add_tag(key, value)
            enc.write_frames(full_pcm)
        with takx.Decoder(many_path) as dec:
            tags = dec.tags
        assert tags == several, tags
        takx.rewrite_tags(many_path, tmp / "py_edited.takx", tags | {"TITLE": "New"})
        with takx.Decoder(tmp / "py_edited.takx") as dec:
            assert dec.tags == several | {"TITLE": "New"}, dec.tags
            assert dec.read_all() == full_pcm
        passed += 1

        # A library without the functions that take lengths refuses such a tag instead of cutting it
        class OldLibrary:
            pass

        assert takx._sized_tag(OldLibrary(), "ARTIST", "One").value_len == 3
        try:
            takx._sized_tag(OldLibrary(), "ARTIST", "One\0Two")
            raise AssertionError("an old library got a tag that it cuts")
        except RuntimeError as err:
            assert "several values" in str(err), err
        passed += 1

        # Two joined files: the first one is decoded, and its tags are not rewritten
        joined = tmp / "py_joined.takx"
        joined.write_bytes(enc_path.read_bytes() + rw_path.read_bytes())
        with takx.Decoder(joined) as dec:
            assert dec.info.total_samples == info.total_samples
            assert dec.trailing_bytes == rw_path.stat().st_size
            assert dec.read_all() == full_pcm
        try:
            takx.rewrite_tags(joined, tmp / "py_none.takx", {"TITLE": "Lost"})
            raise AssertionError("rewrite_tags dropped the second stream")
        except takx.TakxError as err:
            assert str(rw_path.stat().st_size) in str(err), err
        assert not (tmp / "py_none.takx").exists()
        passed += 1

    print(f"SUMMARY [python_bindings_suite]: PASS={passed}, FAIL=0, TOTAL={passed} ({len(vectors)} vectors)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
