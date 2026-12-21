#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""End-to-end verification suite for recursive folder conversion in takc.

Uses Python standard library only. Works standalone against a packaged takc
binary via `--takc <path>`, positional `<path>`, or `TAKC_BIN`.
"""
from __future__ import annotations

import argparse
import hashlib
import math
import os
import re
import signal
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def resolve_takc(cli_arg: str | None) -> str:
    if cli_arg:
        return cli_arg
    env_bin = os.environ.get("TAKC_BIN")
    if env_bin and os.path.exists(env_bin):
        return env_bin
    for rel in ("build/bin/takc.exe", "build/bin/Release/takc.exe", "build/bin/takc", "takc.exe", "takc"):
        p = os.path.join(ROOT, rel)
        if os.path.exists(p):
            return p
    return os.path.join(ROOT, "build", "bin", "takc")


def crc8_flac(data: bytes) -> int:
    crc = 0
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = ((crc << 1) ^ 0x07) & 0xFF if (crc & 0x80) else (crc << 1) & 0xFF
    return crc


def crc16_flac(data: bytes) -> int:
    crc = 0
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x8005) & 0xFFFF if (crc & 0x8000) else (crc << 1) & 0xFFFF
    return crc


def make_pcm16_stereo(n_frames: int, seed: int, sr: int = 44100) -> bytes:
    """Generate deterministic 16-bit little-endian stereo PCM bytes."""
    f1 = 180.0 + (seed * 37) % 520
    f2 = 440.0 + (seed * 73) % 900
    phase = (seed * 0.41) % (2.0 * math.pi)
    out = bytearray(n_frames * 4)
    two_pi_sr = 2.0 * math.pi / sr
    for i in range(n_frames):
        t = two_pi_sr * i
        l_val = int(round(14000.0 * math.sin(f1 * t + phase) + 6000.0 * math.sin(f2 * t)))
        r_val = int(round(13500.0 * math.sin(f1 * t + phase + 0.25) + 5500.0 * math.cos(f2 * t)))
        struct.pack_into("<hh", out, i * 4, max(-32768, min(32767, l_val)), max(-32768, min(32767, r_val)))
    return bytes(out)


def pcm16_le_to_be(pcm_le: bytes) -> bytes:
    samples = struct.unpack(f"<{len(pcm_le) // 2}h", pcm_le)
    return struct.pack(f">{len(samples)}h", *samples)


def write_wav_16s(path: Path, pcm_le: bytes, sr: int = 44100) -> None:
    dlen = len(pcm_le)
    fmt_body = struct.pack("<HHIIHH", 1, 2, sr, sr * 4, 4, 16)
    riff_sz = 4 + 8 + len(fmt_body) + 8 + dlen
    path.write_bytes(
        struct.pack("<4sI4s", b"RIFF", riff_sz, b"WAVE")
        + struct.pack("<4sI", b"fmt ", len(fmt_body))
        + fmt_body
        + struct.pack("<4sI", b"data", dlen)
        + pcm_le
    )


def write_aiff_16s(path: Path, pcm_le: bytes, sr: int = 44100) -> None:
    n_frames = len(pcm_le) // 4
    pcm_be = pcm16_le_to_be(pcm_le)
    # IEEE 754 80-bit extended representation for 44100 Hz
    if sr == 44100:
        sr_ext = b"\x40\x0e\xac\x44\x00\x00\x00\x00\x00\x00"
    elif sr == 48000:
        sr_ext = b"\x40\x0e\xbb\x80\x00\x00\x00\x00\x00\x00"
    else:
        raise ValueError(f"unsupported AIFF sample rate {sr}")
    comm = struct.pack(">hIh", 2, n_frames, 16) + sr_ext
    ssnd = struct.pack(">II", 0, 0) + pcm_be
    body = b"AIFF" + struct.pack(">4sI", b"COMM", len(comm)) + comm + struct.pack(">4sI", b"SSND", len(ssnd)) + ssnd
    path.write_bytes(struct.pack(">4sI", b"FORM", len(body)) + body)


def write_caf_16s(path: Path, pcm_le: bytes, sr: int = 44100) -> None:
    # Big-endian Apple Core Audio Format with lpcm descriptor (little-endian 16-bit signed int)
    caff_hdr = struct.pack(">4sHH", b"caff", 1, 0)
    desc_payload = struct.pack(">d4sIIIII", float(sr), b"lpcm", 2, 4, 1, 2, 16)
    desc_chunk = struct.pack(">4sq", b"desc", len(desc_payload)) + desc_payload
    data_payload = struct.pack(">I", 0) + pcm_le
    data_chunk = struct.pack(">4sq", b"data", len(data_payload)) + data_payload
    path.write_bytes(caff_hdr + desc_chunk + data_chunk)


def write_au_16s(path: Path, pcm_le: bytes, sr: int = 44100) -> None:
    pcm_be = pcm16_le_to_be(pcm_le)
    # Encoding 3 = 16-bit linear PCM (big-endian)
    hdr = struct.pack(">4sIIIII", b".snd", 24, len(pcm_be), 3, sr, 2)
    path.write_bytes(hdr + pcm_be)


def write_flac_16s_verbatim(path: Path, pcm_le: bytes, sr: int = 44100, tags: dict[str, str] | None = None) -> None:
    """Write a minimal RFC 9639 compliant FLAC using verbatim frames."""
    n_frames = len(pcm_le) // 4
    ch = 2
    bps = 16
    md5_digest = hashlib.md5(pcm_le).digest()

    block_size = min(1024, n_frames) if n_frames > 0 else 1024
    packed = (sr << 44) | ((ch - 1) << 41) | ((bps - 1) << 36) | n_frames
    streaminfo = struct.pack(">HH", block_size, block_size) + b"\x00\x00\x00\x00\x00\x00" + packed.to_bytes(8, "big") + md5_digest

    out = bytearray(b"fLaC")
    has_tags = bool(tags)
    si_hdr = (0x00 if has_tags else 0x80) | 0
    out += bytes([si_hdr]) + len(streaminfo).to_bytes(3, "big") + streaminfo

    if has_tags and tags is not None:
        vendor = b"takx-folder-test"
        vc = bytearray(struct.pack("<I", len(vendor)) + vendor + struct.pack("<I", len(tags)))
        for k, v in tags.items():
            entry = f"{k}={v}".encode("utf-8")
            vc += struct.pack("<I", len(entry)) + entry
        out += bytes([0x80 | 4]) + len(vc).to_bytes(3, "big") + vc

    sr_code = {44100: 0b1001, 48000: 0b1010, 22050: 0b1000}.get(sr)
    if sr_code is None:
        raise ValueError(f"unsupported FLAC sample rate {sr}")

    pos = 0
    frame_no = 0
    while pos < n_frames:
        bs = min(block_size, n_frames - pos)
        # Header: sync 0xFFF8, block_size_code=0b0111 (16-bit size-1 follows), sr_code, ch-1, bps=16 (0b100)
        hdr = bytearray(struct.pack(">HBB", 0xFFF8, (0b0111 << 4) | sr_code, ((ch - 1) << 4) | (0b100 << 1)))
        hdr.append(frame_no & 0x7F)
        hdr += struct.pack(">H", bs - 1)
        hdr.append(crc8_flac(hdr))

        samples = struct.unpack_from(f"<{bs * 2}h", pcm_le, pos * 4)
        ch_l = samples[0::2]
        ch_r = samples[1::2]
        frame = bytearray(hdr)
        frame.append(0x02)  # VERBATIM subframe, no wasted bits
        frame += struct.pack(f">{bs}h", *ch_l)
        frame.append(0x02)
        frame += struct.pack(f">{bs}h", *ch_r)
        crc16 = crc16_flac(frame)
        frame += struct.pack(">H", crc16)
        out += frame
        pos += bs
        frame_no += 1

    path.write_bytes(bytes(out))


def read_wav_pcm(path: Path) -> bytes:
    b = path.read_bytes()
    pos = 12
    while pos + 8 <= len(b):
        cid = b[pos : pos + 4]
        csz = struct.unpack_from("<I", b, pos + 4)[0]
        pos += 8
        if cid == b"data":
            return b[pos : pos + csz]
        pos += csz + (csz & 1)
    raise RuntimeError(f"No data chunk in {path}")


def parse_summary(stdout_text: str) -> tuple[int, int, int, int, int, int]:
    m_files = re.search(
        r"Files:\s+(\d+)\s+total\s+\((\d+)\s+converted,\s+(\d+)\s+skipped,\s+(\d+)\s+failed\)",
        stdout_text,
    )
    m_bytes = re.search(r"Bytes:\s+(\d+)\s+before\s+->\s+(\d+)\s+after", stdout_text)
    if not m_files or not m_bytes:
        raise AssertionError(f"Missing summary in stdout:\n{stdout_text}")
    return (
        int(m_files.group(1)),
        int(m_files.group(2)),
        int(m_files.group(3)),
        int(m_files.group(4)),
        int(m_bytes.group(1)),
        int(m_bytes.group(2)),
    )


def run_takc(takc: str, args: list[str]) -> subprocess.CompletedProcess:
    return subprocess.run([takc, *args], capture_output=True, text=True, encoding="utf-8", errors="replace")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("takc_pos", nargs="?", default=None)
    parser.add_argument("--takc", dest="takc_opt", default=None)
    ns = parser.parse_args()
    takc = resolve_takc(ns.takc_opt or ns.takc_pos)

    if not os.path.exists(takc):
        print(f"[FAIL] takc binary not found: {takc}")
        return 1

    passed = 0
    failed = 0

    def check(cond: bool, label: str, detail: str = "") -> None:
        nonlocal passed, failed
        if cond:
            passed += 1
            print(f"  [PASS] {label}" + (f" ({detail})" if detail else ""))
        else:
            failed += 1
            print(f"  [FAIL] {label}" + (f" ({detail})" if detail else ""))

    with tempfile.TemporaryDirectory(prefix="takx_folder_") as tmp_str:
        tmp = Path(tmp_str)
        src_root = tmp / "library"
        out_root = tmp / "encoded"

        subdirs = [
            Path("日本語/アルバム一"),
            Path("Cafe_Été/Disque_1"),
            Path("Кириллица/Треки"),
            Path("Ελληνικά/Μουσική"),
            Path("Album_Ü_ñ/CD_02"),
        ]
        formats = [
            (".wav", write_wav_16s),
            (".flac", write_flac_16s_verbatim),
            (".aiff", write_aiff_16s),
            (".caf", write_caf_16s),
            (".au", write_au_16s),
        ]

        expected_hashes: dict[Path, str] = {}
        flac_tags_expected: dict[Path, dict[str, str]] = {}
        total_generated = 200
        per_fmt = total_generated // len(formats)

        for idx in range(total_generated):
            fmt_idx = idx // per_fmt
            ext, writer = formats[fmt_idx]
            subdir = subdirs[idx % len(subdirs)]
            stem_prefix = ["曲", "Été", "Песня", "Ήχος", "Stück"][idx % 5]
            rel_src = subdir / f"{stem_prefix}_{idx:03d}{ext}"
            full_src = src_root / rel_src
            full_src.parent.mkdir(parents=True, exist_ok=True)
            pcm = make_pcm16_stereo(2048 + (idx % 4) * 256, idx + 1)
            rel_out = rel_src.with_suffix(".takx")
            expected_hashes[rel_out] = hashlib.sha256(pcm).hexdigest()
            if ext == ".flac":
                tags = {"ARTIST": f"Artist_{stem_prefix}_{idx:03d}", "TITLE": f"Track_{idx:03d}"}
                writer(full_src, pcm, tags=tags)
                flac_tags_expected[rel_out] = tags
            else:
                writer(full_src, pcm)

        # Also plant an ignored non-audio file to verify unknown extensions are skipped cleanly
        (src_root / "cover.txt").write_text("not audio", encoding="utf-8")

        print(f"=== 1. Convert {total_generated} files across 5 formats & Unicode nested folders ===")
        r1 = run_takc(takc, ["-e", "-x", "-p2", "-q", str(src_root), str(out_root)])
        check(r1.returncode == 0, "initial 200-file folder convert exits 0", r1.stderr.strip()[:200])
        tot, conv, skip, fail_cnt, b_before, b_after = parse_summary(r1.stdout)
        check(
            (tot, conv, skip, fail_cnt) == (200, 200, 0, 0),
            "initial summary counts match 200/200/0/0",
            f"got {tot}/{conv}/{skip}/{fail_cnt}",
        )
        check(b_before > 0 and b_after > 0 and b_after < b_before, "bytes summary positive & compressed", f"{b_before} -> {b_after}")

        # Verify every single output decodes to its source PCM SHA-256 and FLAC tags survived
        decode_tmp = tmp / "decoded_check.wav"
        mismatches = 0
        tag_mismatches = 0
        for rel_out, exp_hash in expected_hashes.items():
            full_out = out_root / rel_out
            if not full_out.is_file():
                mismatches += 1
                continue
            rd = run_takc(takc, ["-d", "-overwrite", "-q", str(full_out), str(decode_tmp)])
            if rd.returncode != 0 or hashlib.sha256(read_wav_pcm(decode_tmp)).hexdigest() != exp_hash:
                mismatches += 1
            if rel_out in flac_tags_expected:
                rfi = run_takc(takc, ["-fi", str(full_out)])
                for k, v in flac_tags_expected[rel_out].items():
                    if f"{k} = {v}" not in rfi.stdout:
                        tag_mismatches += 1
        check(mismatches == 0, f"all {len(expected_hashes)} decoded PCM SHA-256 hashes match", f"mismatches={mismatches}")
        check(tag_mismatches == 0, f"all {len(flac_tags_expected)} FLAC metadata tag sets preserved", f"mismatches={tag_mismatches}")

        print("\n=== 2. Incremental rerun skips up-to-date files ===")
        r2 = run_takc(takc, ["-e", "-x", "-p2", "-q", str(src_root), str(out_root)])
        check(r2.returncode == 0, "second run exits 0")
        tot2, conv2, skip2, fail2, _, _ = parse_summary(r2.stdout)
        check((tot2, conv2, skip2, fail2) == (200, 0, 200, 0), "second run converts 0 and skips 200", f"got {tot2}/{conv2}/{skip2}/{fail2}")

        print("\n=== 3. Modify 1 file + add 1 new file -> converts exactly 2 ===")
        mod_src = src_root / subdirs[0] / "曲_000.wav"
        mod_pcm = make_pcm16_stereo(2560, 9999)
        write_wav_16s(mod_src, mod_pcm)
        future_t = time.time() + 10.0
        os.utime(mod_src, (future_t, future_t))
        new_rel = subdirs[1] / "Été_new_200.wav"
        new_src = src_root / new_rel
        new_pcm = make_pcm16_stereo(2048, 8888)
        write_wav_16s(new_src, new_pcm)

        r3 = run_takc(takc, ["-e", "-x", "-p2", "-q", str(src_root), str(out_root)])
        check(r3.returncode == 0, "incremental update exits 0")
        tot3, conv3, skip3, fail3, _, _ = parse_summary(r3.stdout)
        check((tot3, conv3, skip3, fail3) == (201, 2, 199, 0), "incremental update converts 2, skips 199", f"got {tot3}/{conv3}/{skip3}/{fail3}")
        rd_mod = run_takc(takc, ["-d", "-overwrite", "-q", str(out_root / subdirs[0] / "曲_000.takx"), str(decode_tmp)])
        check(rd_mod.returncode == 0 and hashlib.sha256(read_wav_pcm(decode_tmp)).hexdigest() == hashlib.sha256(mod_pcm).hexdigest(), "modified file re-encoded with updated PCM")

        print("\n=== 4. Planted corrupt input is reported while rest finish ===")
        corrupt_rel = subdirs[2] / "Песня_corrupt.flac"
        corrupt_src = src_root / corrupt_rel
        corrupt_src.write_bytes(b"fLaC\x80\x00\x00\x05corrupt_payload")
        out_corrupt_test = tmp / "encoded_with_corrupt"
        r4 = run_takc(takc, ["-e", "-x", "-p2", "-q", str(src_root), str(out_corrupt_test)])
        check(r4.returncode == 1, "corrupt input causes exit code 1", f"got {r4.returncode}")
        tot4, conv4, skip4, fail4, _, _ = parse_summary(r4.stdout)
        check((tot4, conv4, skip4, fail4) == (202, 201, 0, 1), "corrupt run converts 201 and reports 1 failure", f"got {tot4}/{conv4}/{skip4}/{fail4}")
        check("Песня_corrupt.flac" in r4.stderr, "corrupt filename reported on stderr")
        check(not (out_corrupt_test / corrupt_rel.with_suffix(".takx")).exists(), "no final .takx written for corrupt input")

        print("\n=== 5. Interrupted run leaves no partial file under a final name ===")
        intr_src = tmp / "intr_src"
        intr_out = tmp / "intr_out"
        intr_src.mkdir()
        for i in range(12):
            p = intr_src / f"long_{i:02d}.wav"
            write_wav_16s(p, make_pcm16_stereo(44100, 500 + i))

        creationflags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
        proc = subprocess.Popen(
            [takc, "-e", "-x", "-p4", "-q", str(intr_src), str(intr_out)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            creationflags=creationflags,
        )
        # Wait until at least one file has finalized AND a subsequent file is mid-write, then terminate.
        deadline = time.time() + 25.0
        saw_temp = False
        while time.time() < deadline and proc.poll() is None:
            if intr_out.exists():
                entries = list(intr_out.iterdir())
                n_final = sum(1 for p in entries if p.suffix == ".takx")
                has_temp = any((".takc_tmp_" in p.name or ".takx_tmp_" in p.name) for p in entries)
                if has_temp:
                    saw_temp = True
                if n_final >= 1 and has_temp:
                    time.sleep(0.05)
                    break
                if n_final >= 2:
                    break
            time.sleep(0.02)

        interrupted_alive = proc.poll() is None
        if interrupted_alive:
            if os.name == "nt":
                proc.terminate()
            else:
                proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=10.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5.0)

        final_files = sorted(intr_out.glob("*.takx")) if intr_out.exists() else []
        bad_partials = []
        for ff in final_files:
            rt = run_takc(takc, ["-t", "-q", str(ff)])
            if rt.returncode != 0:
                bad_partials.append(ff.name)
        check(
            interrupted_alive and len(final_files) >= 1 and len(final_files) < 12 and saw_temp,
            "run was interrupted mid-conversion after finalizing >=1 file",
            f"alive={interrupted_alive}, final={len(final_files)}, saw_temp={saw_temp}",
        )
        check(len(bad_partials) == 0, "interrupted run left 0 invalid files under final .takx names", f"checked={len(final_files)}, bad={bad_partials}")

        # Rerun after interrupt must complete all 12/12 cleanly
        r5 = run_takc(takc, ["-e", "-x", "-p0", "-q", str(intr_src), str(intr_out)])
        check(r5.returncode == 0, "post-interrupt rerun exits 0")
        tot5, conv5, skip5, fail5, _, _ = parse_summary(r5.stdout)
        check(tot5 == 12 and (conv5 + skip5) == 12 and fail5 == 0, "post-interrupt rerun reaches 12/12 valid outputs", f"got {tot5}/{conv5}/{skip5}/{fail5}")

        print("\n=== 6. Nested output directory skip & collision detection ===")
        nested_src = tmp / "nested_src"
        nested_out = nested_src / "takx_out"
        nested_src.mkdir()
        nested_out.mkdir()
        write_wav_16s(nested_src / "a.wav", make_pcm16_stereo(1024, 1))
        write_wav_16s(nested_out / "ignore_me.wav", make_pcm16_stereo(1024, 9))
        r6 = run_takc(takc, ["-e", "-x", "-p0", "-q", str(nested_src), str(nested_out)])
        tot6, conv6, skip6, fail6, _, _ = parse_summary(r6.stdout)
        check(r6.returncode == 0 and (tot6, conv6, skip6, fail6) == (1, 1, 0, 0), "nested output dir is skipped cleanly", f"got {tot6}/{conv6}/{skip6}/{fail6}")

        col_src = tmp / "col_src"
        col_out = tmp / "col_out"
        col_src.mkdir()
        write_wav_16s(col_src / "same.wav", make_pcm16_stereo(1024, 2))
        write_aiff_16s(col_src / "same.aiff", make_pcm16_stereo(1024, 3))
        r7 = run_takc(takc, ["-e", "-x", "-p0", "-q", str(col_src), str(col_out)])
        tot7, conv7, skip7, fail7, _, _ = parse_summary(r7.stdout)
        check(r7.returncode == 1 and (tot7, conv7, skip7, fail7) == (2, 0, 0, 2), "destination collision fails both entries without silent clobber", f"got {tot7}/{conv7}/{skip7}/{fail7}")

    print(f"\nSummary: {passed} passed, {failed} failed")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
