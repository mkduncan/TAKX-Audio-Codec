#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""End-to-end tests for 2.16.0:
  1. Damage never replaces a good output (.flac checksum failure with FFmpeg present,
     .wav silent rot with another preset, -overwrite override, .tak/.takx guard).
  2. `takc --verify --source <music> <library>` in both directions against an oracle
     written from the rules in README.md, plus shell execution of printed restore commands
     on paths containing spaces, `'`, `$`, `&`, and Japanese letters.
  3. A new date and the same size: damage in one spot is told from an edit.

Works with an unpacked packaged takc: pass `--takc <path>` or set `TAKC_BIN`.
Needs only the Python standard library (and ffmpeg on PATH for the FFmpeg checks).
"""
from __future__ import annotations

import argparse
import hashlib
import os
import random
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from dataclasses import dataclass, field
from pathlib import Path

from test_flac_cuesheet import write_flac_with_blocks
from test_folder_convert import (
    make_pcm16_stereo,
    parse_summary,
    read_wav_pcm,
    resolve_takc,
    write_aiff_16s,
    write_au_16s,
    write_caf_16s,
    write_wav_16s,
)

FOLDERS = [
    "日本語/アルバム一",
    "Cafe_Été/Disque_1",
    "Кириллица/Треки",
    "Ελληνικά/Μουσική",
    "Album_Ü_ñ/CD_02",
]
FRAMES = 1500
RECORD = ".takc_state.tsv"


@dataclass
class SourceOracle:
    unchanged: set[str] = field(default_factory=set)
    changed_intact: set[str] = field(default_factory=set)
    changed_meta: set[str] = field(default_factory=set)
    damaged: set[str] = field(default_factory=set)
    moved: dict[str, str] = field(default_factory=dict)  # old -> new
    gone: set[str] = field(default_factory=set)
    new_files: set[str] = field(default_factory=set)
    not_recorded: set[str] = field(default_factory=set)


@dataclass
class ParsedReport:
    changed_intact: set[str] = field(default_factory=set)
    changed_meta: set[str] = field(default_factory=set)
    damaged: dict[str, str] = field(default_factory=dict)  # rel -> detail inside (...)
    restore_cmds: dict[str, str] = field(default_factory=dict)  # rel -> command
    moved: dict[str, str] = field(default_factory=dict)  # old -> new
    gone: set[str] = field(default_factory=set)
    summary: tuple[int, int, int, int, int, int, int, int] | None = None


def norm_rel(s: str) -> str:
    return s.replace("\\", "/")


def parse_verify_source_output(stdout: str) -> ParsedReport:
    rep = ParsedReport()
    last_damaged: str | None = None
    for ln in stdout.splitlines():
        if ln.startswith("  Restore: ") and last_damaged is not None:
            rep.restore_cmds[last_damaged] = ln[len("  Restore: ") :].strip()
            continue
        last_damaged = None
        if ln.startswith("Changed: "):
            rest = ln[len("Changed: ") :]
            m = re.match(r"^(.+?) \(([^()]*)\)$", rest)
            if not m:
                continue
            rel = norm_rel(m.group(1))
            detail = m.group(2)
            if "its audio is intact" in detail:
                rep.changed_intact.add(rel)
            else:
                rep.changed_meta.add(rel)
        elif ln.startswith("Damaged: "):
            rest = ln[len("Damaged: ") :]
            m = re.match(r"^(.+?) \((.*)\)$", rest)
            if not m:
                continue
            rel = norm_rel(m.group(1))
            rep.damaged[rel] = m.group(2)
            last_damaged = rel
        elif ln.startswith("Moved: "):
            rest = ln[len("Moved: ") :]
            if " -> " in rest:
                old_s, new_s = rest.split(" -> ", 1)
                rep.moved[norm_rel(old_s)] = norm_rel(new_s)
        elif ln.startswith("Gone: "):
            rep.gone.add(norm_rel(ln[len("Gone: ") :]))
        elif ln.startswith("Sources: "):
            m = re.match(
                r"^Sources: (\d+) recorded \((\d+) unchanged, (\d+) changed, (\d+) damaged, "
                r"(\d+) moved, (\d+) gone\), (\d+) new, (\d+) not recorded$",
                ln,
            )
            if m:
                rep.summary = tuple(int(g) for g in m.groups())  # type: ignore[assignment]
    return rep


def flip_byte_in_file(path: Path, offset: int, keep_mtime: bool) -> None:
    st = os.stat(path)
    data = bytearray(path.read_bytes())
    data[offset] ^= 0x55
    path.write_bytes(bytes(data))
    if keep_mtime:
        os.utime(path, ns=(st.st_atime_ns, st.st_mtime_ns))
    else:
        os.utime(path, ns=(st.st_atime_ns, st.st_mtime_ns + 5_000_000_000))


def find_flac_audio_offset(data: bytes) -> int:
    """Return an offset inside the first FLAC audio frame body (after metadata blocks)."""
    assert data[:4] == b"fLaC"
    pos = 4
    while True:
        hdr = data[pos]
        blen = (data[pos + 1] << 16) | (data[pos + 2] << 8) | data[pos + 3]
        pos += 4 + blen
        if hdr & 0x80:
            break
    # Offset inside the frame body/footer so CRC-16 or subframe decode fails.
    return min(len(data) - 2, pos + max(10, (len(data) - pos) // 2))


def find_flac_tag_offset(data: bytes, marker: bytes) -> int:
    idx = data.find(marker)
    assert idx >= 0, f"marker {marker!r} not found in FLAC"
    return idx


def find_tak_audio_offset(data: bytes) -> int:
    """Return an offset inside TAK audio frames (past metadata blocks, before APEv2 tag)."""
    assert data[:4] == b"tBaK"
    pos = 4
    while pos + 4 <= len(data):
        btype = data[pos] & 0x7F
        blen = data[pos + 1] | (data[pos + 2] << 8) | (data[pos + 3] << 16)
        pos += 4
        if btype == 0:
            break
        pos += blen
    ape_idx = data.find(b"APETAGEX", pos)
    end = ape_idx if ape_idx > pos else len(data)
    return pos + max(4, (end - pos) // 2)


def find_takx_audio_offset(data: bytes) -> int:
    """Return an offset inside the first TAK-X audio frame chunk."""
    assert data[:4] == b"TKX2"
    pos = 32  # 32-byte TKX2 stream header
    while pos + 9 <= len(data):
        ctype = data[pos]
        plen = struct.unpack_from("<Q", data, pos + 1)[0]
        if ctype == 0x01 and plen > 8:  # AudioFrame
            return pos + 9 + int(plen // 2)
        pos += 9 + int(plen) + 4
    return len(data) // 2


def decode_to_pcm_md5(takc: str, path: Path, tmp_dir: Path, tag: str) -> str:
    """Decode any supported audio file through takc into canonical WAV and return its PCM MD5."""
    ext = path.suffix.lower()
    if ext == ".wav":
        return hashlib.md5(read_wav_pcm(path)).hexdigest()
    mid_wav = tmp_dir / f"check_{tag}.wav"
    if ext in (".tak", ".takx"):
        r = subprocess.run(
            [takc, "-d", "-overwrite", "-q", str(path), str(mid_wav)],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        assert r.returncode == 0, f"decode {path} failed: {r.stderr}"
        return hashlib.md5(read_wav_pcm(mid_wav)).hexdigest()
    # Foreign format (.flac, .aiff, .caf, .au, .w64, .rf64, ...): encode to temp .takx then decode to WAV.
    mid_takx = tmp_dir / f"check_{tag}.takx"
    r1 = subprocess.run(
        [takc, "-e", "-x", "-p0", "-overwrite", "-q", str(path), str(mid_takx)],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    assert r1.returncode == 0, f"encode {path} failed: {r1.stderr}"
    r2 = subprocess.run(
        [takc, "-d", "-overwrite", "-q", str(mid_takx), str(mid_wav)],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    assert r2.returncode == 0, f"decode {mid_takx} failed: {r2.stderr}"
    return hashlib.md5(read_wav_pcm(mid_wav)).hexdigest()


def write_silent_ape(path: Path) -> int:
    """Write two frames of silence as Monkey's Audio, which FFmpeg reads but cannot write.

    Returns the offset of the first frame's checksum."""
    blocks = 73728
    crc = (zlib.crc32(bytes(4 * blocks)) >> 1) | 0x80000000
    frame = struct.pack("<6I", crc, 3, 0, 0, 0, 0)  # flags 3: both channels are silent
    head_len = 52 + 24 + 8
    path.write_bytes(
        b"MAC "
        + struct.pack("<HH7I", 3990, 0, 52, 24, 8, 0, 2 * len(frame), 0, 0)
        + bytes(16)
        + struct.pack("<HHIIIHHI", 1000, 0, blocks, blocks, 2, 16, 2, 44100)
        + struct.pack("<II", head_len, head_len + len(frame))
        + 2 * frame
    )
    return head_len


def edit_file(path: Path, offset: int, new: bytes) -> None:
    """Replace bytes and give the file a new date."""
    st = os.stat(path)
    data = bytearray(path.read_bytes())
    assert offset + len(new) <= len(data)
    data[offset : offset + len(new)] = new
    path.write_bytes(bytes(data))
    os.utime(path, ns=(st.st_atime_ns, st.st_mtime_ns + 5_000_000_000))


def run_shell_command(cmd: str, takc_dir: str, cwd: Path) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    env["PATH"] = takc_dir + os.pathsep + env.get("PATH", "")
    if os.name == "nt":
        # Pass a raw command string (not a list) so Python's list2cmdline does not escape
        # inner quotes as \", and /s strips only the single outer quote pair around cmd.
        return subprocess.run(
            f'cmd.exe /d /s /c "{cmd}"',
            cwd=str(cwd),
            env=env,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
    return subprocess.run(
        ["sh", "-c", cmd],
        cwd=str(cwd),
        env=env,
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def write_wav_24s(path: Path, frames: int, seed: int) -> None:
    rng = random.Random(seed)
    pcm = bytearray()
    for _ in range(frames * 2):
        v = rng.randint(-8_000_000, 8_000_000)
        pcm.extend(struct.pack("<i", v)[:3])
    data_sz = len(pcm)
    hdr = struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF",
        36 + data_sz,
        b"WAVE",
        b"fmt ",
        16,
        1,
        2,
        44100,
        44100 * 2 * 3,
        6,
        24,
        b"data",
        data_sz,
    )
    path.write_bytes(hdr + bytes(pcm))


def main() -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    parser = argparse.ArgumentParser()
    parser.add_argument("--takc", default=None)
    parser.add_argument("--require-ffmpeg", action="store_true")
    parser.add_argument("--item1-only", action="store_true")
    args = parser.parse_args()

    takc = os.path.abspath(resolve_takc(args.takc))
    if not os.path.exists(takc):
        print(f"[FAIL] takc binary not found: {takc}")
        return 1
    takc_dir = os.path.dirname(takc)
    has_ffmpeg = shutil.which("ffmpeg") is not None
    if args.require_ffmpeg and not has_ffmpeg:
        print("[FAIL] --require-ffmpeg set, but ffmpeg is not on PATH")
        return 1

    counts = {"passed": 0, "failed": 0}
    rng = random.Random(2160)

    def check(cond: bool, label: str, detail: str = "") -> None:
        counts["passed" if cond else "failed"] += 1
        print(f"  [{'PASS' if cond else 'FAIL'}] {label}" + (f" ({detail})" if detail and not cond else ""))

    def run(*cli_args: object, stop: str = "", cwd: Path | None = None) -> subprocess.CompletedProcess[str]:
        env = {**os.environ, "TAKC_TEST_STOP": stop} if stop else dict(os.environ)
        return subprocess.run(
            [takc, *map(str, cli_args)],
            cwd=str(cwd) if cwd else None,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            env=env,
        )

    def pcm_rand(frames: int = FRAMES) -> bytes:
        return rng.randbytes(4 * frames)

    with tempfile.TemporaryDirectory(prefix="takx_source_") as td:
        work = Path(td)
        tmp_chk = work / "tmp_chk"
        tmp_chk.mkdir()

        # =====================================================================
        print("=== 1. Damage never replaces a good file ===")
        # =====================================================================
        d1_src = work / "d1_src"
        d1_lib = work / "d1_lib"
        d1_src.mkdir()

        flac_pcm = make_pcm16_stereo(4096, 101)
        wav_pcm = make_pcm16_stereo(4096, 102)
        keep_pcm = make_pcm16_stereo(4096, 103)
        write_flac_with_blocks(d1_src / "track.flac", flac_pcm, [("TITLE", "GoodFlac")], [], [])
        write_wav_16s(d1_src / "rot.wav", wav_pcm)
        write_wav_16s(d1_src / "healthy.wav", keep_pcm)

        r0 = run("-e", "-x", "-p1", "-q", d1_src, d1_lib)
        check(r0.returncode == 0 and parse_summary(r0.stdout)[:4] == (3, 3, 0, 0), "initial folder encode succeeds")
        good_flac_out = (d1_lib / "track.takx").read_bytes()
        good_wav_out = (d1_lib / "rot.takx").read_bytes()

        # 1a. Corrupt FLAC audio frame AND advance mtime (so folder mode re-converts it).
        # With FFmpeg present, 2.15.0 handed this to FFmpeg and replaced good_flac_out.
        flac_bytes = (d1_src / "track.flac").read_bytes()
        flip_byte_in_file(d1_src / "track.flac", find_flac_audio_offset(flac_bytes), keep_mtime=False)

        r_flac = run("-e", "-x", "-p1", "-q", d1_src, d1_lib)
        check(
            r_flac.returncode == 1
            and parse_summary(r_flac.stdout)[:4] == (3, 0, 2, 1)
            and "track.flac" in r_flac.stderr
            and (d1_lib / "track.takx").read_bytes() == good_flac_out,
            f"damaged .flac (new date, ffmpeg={has_ffmpeg}) keeps good output and exits 1",
            f"rc={r_flac.returncode}, sum={parse_summary(r_flac.stdout)[:4]}, err={r_flac.stderr.strip()[:200]!r}",
        )

        # Single-file damaged .flac must also fail without FFmpeg fallback.
        single_out = work / "single_damaged.takx"
        r_single = run("-e", "-x", "-p0", "-overwrite", "-q", d1_src / "track.flac", single_out)
        check(
            r_single.returncode == 1 and not single_out.exists(),
            "single-file damaged .flac fails without falling back to FFmpeg",
            f"rc={r_single.returncode}, err={r_single.stderr.strip()[:200]!r}",
        )

        if has_ffmpeg:
            # --backend=ffmpeg still decodes what is left of a damaged .flac.
            ff_out = work / "single_ff.takx"
            r_ff = run("-e", "-x", "-p0", "-overwrite", "-q", "--backend=ffmpeg", d1_src / "track.flac", ff_out)
            check(
                r_ff.returncode == 0 and ff_out.is_file(),
                "--backend=ffmpeg still decodes damaged .flac when explicitly requested",
                f"rc={r_ff.returncode}, err={r_ff.stderr.strip()[:200]!r}",
            )
            # Another format (WAV) misnamed .flac still falls back to FFmpeg in auto mode.
            misnamed = work / "actually_wav.flac"
            write_wav_16s(misnamed, keep_pcm)
            mis_out = work / "misnamed.takx"
            r_mis = run("-e", "-x", "-p0", "-overwrite", "-q", misnamed, mis_out)
            check(
                r_mis.returncode == 0
                and mis_out.is_file()
                and decode_to_pcm_md5(takc, mis_out, tmp_chk, "mis") == hashlib.md5(keep_pcm).hexdigest(),
                "another format under .flac name still falls back to FFmpeg in auto mode",
                f"rc={r_mis.returncode}, err={r_mis.stderr.strip()[:200]!r}",
            )
        else:
            print("  [SKIP] ffmpeg not on PATH; skipping --backend=ffmpeg and misnamed-.flac fallback checks")

        # Restore healthy track.flac so we isolate 1b cleanly.
        write_flac_with_blocks(d1_src / "track.flac", flac_pcm, [("TITLE", "GoodFlac")], [], [])
        r_fix = run("-e", "-x", "-p1", "-q", d1_src, d1_lib)
        check(r_fix.returncode == 0, "restored healthy .flac converts cleanly")

        # 1b. Silent rot in .wav (same size and mtime), re-converted with another preset (-p2).
        # 2.15.0 overwrote rot.takx with the rotted audio.
        flip_byte_in_file(d1_src / "rot.wav", 100, keep_mtime=True)
        r_rot = run("-e", "-x", "-p2", "-q", d1_src, d1_lib)
        check(
            r_rot.returncode == 1
            and parse_summary(r_rot.stdout)[:4] == (3, 2, 0, 1)
            and "rot.wav" in r_rot.stderr
            and (d1_lib / "rot.takx").read_bytes() == good_wav_out,
            "silently rotted .wav converted with another preset keeps good output and exits 1",
            f"rc={r_rot.returncode}, sum={parse_summary(r_rot.stdout)[:4]}, err={r_rot.stderr.strip()[:200]!r}",
        )
        check(
            decode_to_pcm_md5(takc, d1_lib / "rot.takx", tmp_chk, "rot_kept") == hashlib.md5(wav_pcm).hexdigest(),
            "kept output for silently rotted .wav still decodes to original audio",
        )

        # -overwrite replaces it when requested.
        r_ov = run("-e", "-x", "-p2", "-overwrite", "-q", d1_src, d1_lib)
        check(
            r_ov.returncode == 0
            and parse_summary(r_ov.stdout)[:4] == (3, 3, 0, 0)
            and decode_to_pcm_md5(takc, d1_lib / "rot.takx", tmp_chk, "rot_ov") != hashlib.md5(wav_pcm).hexdigest(),
            "-overwrite replaces the output of a silently rotted .wav",
            f"rc={r_ov.returncode}, sum={parse_summary(r_ov.stdout)[:4]}",
        )

        # 1b2. Silent rot after the source folder itself was moved/renamed (>1 MiB WAV, byte flipped outside the
        # 16x64 KiB sample windows so sample_hash still establishes source lineage across the moved root).
        mv_rot_src1 = work / "mv_rot_src1"
        mv_rot_src2 = work / "mv_rot_src2"
        mv_rot_lib = work / "mv_rot_lib"
        mv_rot_src1.mkdir()
        big_pcm = make_pcm16_stereo(655360, 19)  # 2,621,440 bytes PCM (~2.5 MiB)
        write_wav_16s(mv_rot_src1 / "big.wav", big_pcm)
        r_big0 = run("-e", "-x", "-p0", "-q", mv_rot_src1, mv_rot_lib)
        check(r_big0.returncode == 0, "baseline 2.5 MiB .wav converts cleanly")
        good_big_out = (mv_rot_lib / "big.takx").read_bytes()
        mv_rot_src1.rename(mv_rot_src2)
        # Offset 100,000 sits strictly between sample piece 0 [0, 65536) and piece 1 [170396, 235932).
        flip_byte_in_file(mv_rot_src2 / "big.wav", 100000, keep_mtime=True)
        r_big_rot = run("-e", "-x", "-p1", "-q", mv_rot_src2, mv_rot_lib)
        check(
            r_big_rot.returncode == 1
            and parse_summary(r_big_rot.stdout)[:4] == (1, 0, 0, 1)
            and "big.wav" in r_big_rot.stderr
            and (mv_rot_lib / "big.takx").read_bytes() == good_big_out
            and decode_to_pcm_md5(takc, mv_rot_lib / "big.takx", tmp_chk, "big_kept")
            == hashlib.md5(big_pcm).hexdigest(),
            "moved source folder still refuses silently rotted .wav outside sampled regions",
            f"rc={r_big_rot.returncode}, err={r_big_rot.stderr.strip()[:200]!r}",
        )
        r_big_ov = run("-e", "-x", "-p1", "-overwrite", "-q", mv_rot_src2, mv_rot_lib)
        check(
            r_big_ov.returncode == 0
            and decode_to_pcm_md5(takc, mv_rot_lib / "big.takx", tmp_chk, "big_ov") != hashlib.md5(big_pcm).hexdigest(),
            "-overwrite replaces moved silently rotted .wav when requested",
            f"rc={r_big_ov.returncode}",
        )

        # 1c. Guard: damaged .tak and .takx sources keep their good outputs on re-conversion.
        d1_tak_src = work / "d1_tak_src"
        d1_tak_out = work / "d1_tak_out"
        d1_tak_src.mkdir()
        src_w1 = work / "g1.wav"
        src_w2 = work / "g2.wav"
        write_wav_16s(src_w1, flac_pcm)
        write_wav_16s(src_w2, wav_pcm)
        check(run("-e", "-x", "-p0", "-q", src_w1, d1_tak_src / "a.takx").returncode == 0, "made guard .takx")
        check(run("-e", "-tak", "-p0", "-md5", "-q", src_w2, d1_tak_src / "b.tak").returncode == 0, "made guard .tak")
        check(run("-d", "-f=flac", "-q", d1_tak_src, d1_tak_out).returncode == 0, "initial decode guard .tak/.takx")
        good_a_flac = (d1_tak_out / "a.flac").read_bytes()
        good_b_flac = (d1_tak_out / "b.flac").read_bytes()
        flip_byte_in_file(d1_tak_src / "a.takx", find_takx_audio_offset((d1_tak_src / "a.takx").read_bytes()), False)
        flip_byte_in_file(d1_tak_src / "b.tak", find_tak_audio_offset((d1_tak_src / "b.tak").read_bytes()), False)
        r_guard = run("-d", "-f=flac", "-q", d1_tak_src, d1_tak_out)
        check(
            r_guard.returncode == 1
            and (d1_tak_out / "a.flac").read_bytes() == good_a_flac
            and (d1_tak_out / "b.flac").read_bytes() == good_b_flac,
            "guard: damaged .tak and .takx sources keep their good outputs",
            f"rc={r_guard.returncode}, err={r_guard.stderr.strip()[:200]!r}",
        )

        # 1d. A .flac damaged at its start is refused as well, and so are damaged files of the lossless formats that
        # only FFmpeg reads: it goes on after an error and exits with 0.
        hd_src = work / "hd_src"
        hd_lib = work / "hd_lib"
        hd_src.mkdir()
        hd_pcm = rng.randbytes(4 * 44100)
        hd_wav = tmp_chk / "hd.wav"
        write_wav_16s(hd_wav, hd_pcm)
        # STREAMINFO: rate (20 bits), channels - 1 (3), bits - 1 (5) and samples (36) at byte 18, MD5 at byte 26
        si_rate, si_channels, si_samples, si_md5 = 18, 20, 22, 26
        damage: dict[str, tuple[int, bytes]] = {}
        for name in ("zeros", "marker", "channels", "rate", "frame"):
            write_flac_with_blocks(hd_src / f"{name}.flac", hd_pcm, [("TITLE", name)], [], [])
        flac = (hd_src / "channels.flac").read_bytes()
        assert struct.unpack_from(">Q", flac, si_rate)[0] >> 36 == (44100 << 8) | (1 << 5) | 15
        damage["zeros.flac"] = (0, bytes(4096))
        damage["marker.flac"] = (0, b"fLaX")
        damage["channels.flac"] = (si_channels, bytes([(flac[si_channels] & 0xF1) | (2 << 1)]))
        damage["rate.flac"] = (si_rate, bytes([0, 0, flac[si_channels] & 0x0F]))
        framed = (hd_src / "frame.flac").read_bytes()
        body = find_flac_audio_offset(framed)
        damage["frame.flac"] = (body, bytes([framed[body] ^ 0x55]))
        if has_ffmpeg:
            tones = tmp_chk / "tones.wav"
            write_wav_16s(tones, make_pcm16_stereo(44100, 804))
            for name, codec, wav in (
                ("wavpack.wv", "wavpack", hd_wav),
                ("trueaudio.tta", "tta", hd_wav),
                ("alac.m4a", "alac", tones),
            ):
                made = subprocess.run(
                    ["ffmpeg", "-nostdin", "-y", "-v", "error", "-i", str(wav), "-c:a", codec, str(hd_src / name)],
                    capture_output=True,
                    text=True,
                )
                assert made.returncode == 0, made.stderr
                data = (hd_src / name).read_bytes()
                mid = len(data) // 2
                # ALAC has no checksum: only damage that breaks its syntax shows.
                damage[name] = (mid, bytes(4096)) if codec == "alac" else (mid, bytes([data[mid] ^ 0x55]))
            ape_crc = write_silent_ape(hd_src / "monkeys.ape")
            damage["monkeys.ape"] = (ape_crc, bytes([(hd_src / "monkeys.ape").read_bytes()[ape_crc] ^ 0x55]))
        else:
            print("  [SKIP] ffmpeg not on PATH; skipping damaged .wv, .tta, .ape and .m4a")
        r_hd = run("-e", "-x", "-p0", "-q", hd_src, hd_lib)
        check(
            r_hd.returncode == 0 and parse_summary(r_hd.stdout)[:4] == (len(damage), len(damage), 0, 0),
            f"{len(damage)} healthy .flac, .wv, .tta, .ape and .m4a files convert",
            f"rc={r_hd.returncode}, sum={parse_summary(r_hd.stdout)[:4]}, err={r_hd.stderr.strip()[:400]!r}",
        )
        good = {n: (hd_lib / n).with_suffix(".takx").read_bytes() for n in damage}
        for name, (offset, new) in damage.items():
            edit_file(hd_src / name, offset, new)
        r_hd = run("-e", "-x", "-p0", "-q", hd_src, hd_lib)
        check(
            r_hd.returncode == 1 and parse_summary(r_hd.stdout)[:4] == (len(damage), 0, 0, len(damage)),
            "every damaged one of them fails in a folder",
            f"rc={r_hd.returncode}, sum={parse_summary(r_hd.stdout)[:4]}",
        )
        for name in damage:
            check(
                name in r_hd.stderr and (hd_lib / name).with_suffix(".takx").read_bytes() == good[name],
                f"folder: damaged {name} keeps its good copy",
                f"err={r_hd.stderr.strip()[:400]!r}",
            )
            hd_one = tmp_chk / "hd_one.takx"
            hd_one.write_bytes(good[name])
            r_one = run("-e", "-x", "-p0", "-overwrite", "-q", hd_src / name, hd_one)
            check(
                r_one.returncode == 1 and hd_one.read_bytes() == good[name],
                f"single file: damaged {name} keeps its good copy",
                f"rc={r_one.returncode}, err={r_one.stderr.strip()[:300]!r}",
            )

        # A wrong total alone: with an MD5 that matches, all of the audio is there. Without one it may be cut off.
        for name, samples, with_md5 in (
            ("more", 54100, True),
            ("fewer", 34100, True),
            ("more_no_md5", 54100, False),
            ("fewer_no_md5", 34100, False),
        ):
            p = tmp_chk / f"{name}.flac"
            data = bytearray(flac)
            struct.pack_into(">I", data, si_samples, samples)
            if not with_md5:
                data[si_md5 : si_md5 + 16] = bytes(16)
            p.write_bytes(bytes(data))
            t_out = tmp_chk / f"{name}.takx"
            r_t = run("-e", "-x", "-p0", "-q", p, t_out)
            if with_md5:
                check(
                    r_t.returncode == 0
                    and f"declares {samples} samples and it holds 44100" in r_t.stderr
                    and decode_to_pcm_md5(takc, t_out, tmp_chk, name) == hashlib.md5(hd_pcm).hexdigest(),
                    f".flac with a total of {samples} instead of 44100 and a matching MD5 converts with a warning",
                    f"rc={r_t.returncode}, err={r_t.stderr.strip()[:300]!r}",
                )
            else:
                check(
                    r_t.returncode == 1 and not t_out.exists(),
                    f".flac with a total of {samples} instead of 44100 and no MD5 is refused",
                    f"rc={r_t.returncode}, err={r_t.stderr.strip()[:300]!r}",
                )

        if has_ffmpeg:
            # An .mp3 named .flac still converts, with an ID3 tag before it and without one.
            for tagged in (True, False):
                mp3 = tmp_chk / f"mp3_{tagged}.flac"
                made = subprocess.run(
                    ["ffmpeg", "-nostdin", "-y", "-v", "error", "-i", str(hd_wav), "-c:a", "libmp3lame", "-metadata",
                     "title=Tagged", "-id3v2_version", "3" if tagged else "0", "-f", "mp3", str(mp3)],
                    capture_output=True,
                    text=True,
                )
                assert made.returncode == 0 and (mp3.read_bytes()[:3] == b"ID3") == tagged, made.stderr
                r_mp3 = run("-e", "-x", "-p0", "-q", mp3, tmp_chk / f"mp3_{tagged}.takx")
                check(
                    r_mp3.returncode == 0,
                    f".mp3 named .flac still converts ({'with' if tagged else 'without'} an ID3 tag)",
                    f"rc={r_mp3.returncode}, err={r_mp3.stderr.strip()[:300]!r}",
                )

        if args.item1_only:
            print(f"\nSUMMARY [folder_source_item1]: PASS={counts['passed']}, FAIL={counts['failed']}")
            return 0 if counts["failed"] == 0 else 1

        # =====================================================================
        print("\n=== 2. 200 files across 5 formats -> .takx library (--verify --source oracle) ===")
        # =====================================================================
        music200 = work / "music200"
        lib200 = work / "lib200"
        writers = [
            (".wav", write_wav_16s),
            (".flac", None),
            (".aiff", write_aiff_16s),
            (".caf", write_caf_16s),
            (".au", write_au_16s),
        ]
        files200: list[tuple[str, str, bytes]] = []  # (rel_posix, ext, pcm)
        for idx in range(200):
            ext, writer = writers[idx // 40]
            rel = f"{FOLDERS[idx % 5]}/track_{idx:03d}{ext}"
            p = music200 / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            p_pcm = pcm_rand(FRAMES)
            files200.append((rel, ext, p_pcm))
            if writer is not None:
                writer(p, p_pcm)
            else:
                write_flac_with_blocks(p, p_pcm, [("TITLE", f"TAG_MARKER_{idx:03d}"), ("ARTIST", "Tester")], [], [])

        r_enc200 = run("-e", "-x", "-p0", "-q", music200, lib200)
        check(
            r_enc200.returncode == 0 and parse_summary(r_enc200.stdout)[:4] == (200, 200, 0, 0),
            "200 files in 5 formats converted to .takx library",
            f"rc={r_enc200.returncode}, sum={parse_summary(r_enc200.stdout)[:4]}",
        )

        # Clean run: all 200 unchanged, exit 0.
        r_clean = run("--verify", "--source", music200, lib200)
        rep_clean = parse_verify_source_output(r_clean.stdout)
        check(
            r_clean.returncode == 0
            and rep_clean.summary == (200, 200, 0, 0, 0, 0, 0, 0)
            and not rep_clean.damaged
            and not rep_clean.changed_intact
            and not rep_clean.changed_meta
            and not rep_clean.moved
            and not rep_clean.gone,
            "clean 200-file library reports 200 unchanged and exits 0",
            f"rc={r_clean.returncode}, summary={rep_clean.summary}",
        )

        # Mutate subsets of each 40-file format group and track exact oracle expectations.
        # Group indices: 0..39 wav, 40..79 flac, 80..119 aiff, 120..159 caf, 160..199 au
        want = SourceOracle()
        new_date: set[str] = set()  # damaged ones that may have been edited before
        for g in range(5):
            base = g * 40
            ext = writers[g][0]
            for off in range(40):
                idx = base + off
                rel, _, p_pcm = files200[idx]
                p = music200 / rel
                if off in (0, 1, 2):
                    # Flip a byte in audio, keeping mtime -> damaged for all 5 formats
                    if ext == ".flac":
                        flip_byte_in_file(p, find_flac_audio_offset(p.read_bytes()), keep_mtime=True)
                    else:
                        flip_byte_in_file(p, len(p.read_bytes()) // 2, keep_mtime=True)
                    want.damaged.add(rel)
                elif off in (3, 4):
                    # Flip a byte in audio with NEW mtime:
                    # .flac -> own check fails -> damaged; others -> only one sample differs from the copy -> damaged
                    where = find_flac_audio_offset(p.read_bytes()) if ext == ".flac" else len(p.read_bytes()) // 2
                    flip_byte_in_file(p, where, keep_mtime=False)
                    want.damaged.add(rel)
                    new_date.add(rel)
                elif off in (5, 6):
                    # Retag FLAC (keep mtime on 5, new mtime on 6) -> audio intact -> changed_intact;
                    # For non-FLAC: edit content & change size (new audio) -> changed_meta
                    if ext == ".flac":
                        flip_byte_in_file(
                            p, find_flac_tag_offset(p.read_bytes(), f"TAG_MARKER_{idx:03d}".encode()), keep_mtime=(off == 5)
                        )
                        want.changed_intact.add(rel)
                    else:
                        writers[g][1](p, pcm_rand(FRAMES + 200))
                        want.changed_meta.add(rel)
                elif off in (7, 8):
                    # Touch mtime without changing bytes -> unchanged!
                    st = os.stat(p)
                    os.utime(p, ns=(st.st_atime_ns, st.st_mtime_ns + 10_000_000_000))
                    want.unchanged.add(rel)
                elif off in (9, 10):
                    # Move file to another folder (with new mtime on 10)
                    new_rel = f"Moved_Dir/moved_{idx:03d}{ext}"
                    dst_p = music200 / new_rel
                    dst_p.parent.mkdir(parents=True, exist_ok=True)
                    shutil.move(str(p), str(dst_p))
                    if off == 10:
                        st = os.stat(dst_p)
                        os.utime(dst_p, ns=(st.st_atime_ns, st.st_mtime_ns + 7_000_000_000))
                    want.moved[rel] = new_rel
                elif off in (11, 12):
                    # Delete file -> gone
                    p.unlink()
                    want.gone.add(rel)
                else:
                    want.unchanged.add(rel)

        # Add 3 brand-new files + 1 non-audio file (ignored).
        for n in range(3):
            np = music200 / f"NewAlbum/new_{n}.wav"
            np.parent.mkdir(parents=True, exist_ok=True)
            write_wav_16s(np, pcm_rand(FRAMES + 30 + n))
            want.new_files.add(f"NewAlbum/new_{n}.wav")
        (music200 / "notes.txt").write_text("not audio\n", encoding="utf-8")

        # Test both `--source=<dir>` and `--source <dir>`.
        r_mut = run("--verify", f"--source={music200}", lib200)
        rep = parse_verify_source_output(r_mut.stdout)
        exp_summary = (
            len(want.unchanged)
            + len(want.changed_intact)
            + len(want.changed_meta)
            + len(want.damaged)
            + len(want.moved)
            + len(want.gone),
            len(want.unchanged),
            len(want.changed_intact) + len(want.changed_meta),
            len(want.damaged),
            len(want.moved),
            len(want.gone),
            len(want.new_files),
            len(want.not_recorded),
        )
        check(
            r_mut.returncode == 1
            and rep.summary == exp_summary
            and set(rep.damaged.keys()) == want.damaged
            and rep.changed_intact == want.changed_intact
            and rep.changed_meta == want.changed_meta
            and rep.moved == want.moved
            and rep.gone == want.gone,
            "200-file encode-direction report matches README oracle exactly",
            f"rc={r_mut.returncode}, sum={rep.summary} vs {exp_summary}, "
            f"dmg_diff={set(rep.damaged)^want.damaged}, "
            f"intact_diff={rep.changed_intact^want.changed_intact}, "
            f"meta_diff={rep.changed_meta^want.changed_meta}, "
            f"moved_diff={set(rep.moved.items())^set(want.moved.items())}, "
            f"gone_diff={rep.gone^want.gone}",
        )
        for threads in ("-tn1", "-tn4"):
            r_thr = run("--verify", threads, "--source", music200, lib200)
            check(
                (r_thr.returncode, r_thr.stdout, r_thr.stderr) == (r_mut.returncode, r_mut.stdout, r_mut.stderr),
                f"the same report with {threads}",
                f"rc={r_thr.returncode}, err={r_thr.stderr.strip()[:300]!r}",
            )
        two = work / "two"
        two_lib = work / "two_lib"
        two.mkdir()
        for name in ("a.wav", "b.wav"):
            write_wav_16s(two / name, pcm_rand(FRAMES))
        r = run("-e", "-x", "-p0", two, two_lib)
        assert r.returncode == 0, r.stderr
        flag = work / "go_two"
        first = subprocess.Popen(
            [str(takc), "--verify", "-tn4", "--source", str(two), str(two_lib)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env={**os.environ, "TAKC_TEST_STOP": f"wait:verify_source:{flag}"},
        )
        deadline = time.monotonic() + 60
        while not Path(str(flag) + ".reached").exists() and first.poll() is None and time.monotonic() < deadline:
            time.sleep(0.01)
        time.sleep(0.5)  # b.wav is read ahead meanwhile
        write_wav_16s(two / "b.wav", pcm_rand(FRAMES))
        flag.touch()
        out, err = first.communicate()
        check(
            b"Changed: b.wav" in out and b"1 unchanged, 1 changed" in out,
            "an original that changes after it was read ahead is read again",
            f"rc={first.returncode}, out={out[-400:]!r}, err={err[-200:]!r}",
        )
        check(
            all(
                (k in new_date) == ("copy holds the audio as it was at the last conversion" in rep.damaged[k])
                and (k in new_date) != ("copy still holds the audio" in rep.damaged[k])
                and (k in new_date) != (" -overwrite " in rep.restore_cmds[k])
                for k in want.damaged
            ),
            "every damaged file in 200-file run reports intact copy and restore command",
        )

        # =====================================================================
        print("\n=== 3. Reverse direction: .takx, .takx+.takxc, .tak (with/without MD5) -> .flac & .wav ===")
        # =====================================================================
        rev_src = work / "rev_src"
        rev_flac = work / "rev_flac"
        rev_wav = work / "rev_wav"
        rev_src.mkdir()

        # Build 4 groups of 10 files each = 40 files:
        # 0..9: .takx, 10..19: .takx + .takxc (hybrid), 20..29: .tak with -md5, 30..39: .tak without -md5
        rev_meta: list[tuple[str, str, bytes]] = []  # (rel, kind, pcm)
        for i in range(40):
            kind_idx = i // 10
            sub = FOLDERS[i % 5]
            (rev_src / sub).mkdir(parents=True, exist_ok=True)
            p_pcm = pcm_rand(FRAMES * 2)  # 3000 frames so hybrid lossy has real residual
            wtmp = tmp_chk / f"rev_{i}.wav"
            write_wav_16s(wtmp, p_pcm)
            if kind_idx == 0:
                rel = f"{sub}/x_{i:02d}.takx"
                r = run("-e", "-x", "-p0", "-tt", f"TITLE=XTAG_{i:02d}", "-q", wtmp, rev_src / rel)
                assert r.returncode == 0, r.stderr
                rev_meta.append((rel, "takx", p_pcm))
            elif kind_idx == 1:
                rel = f"{sub}/h_{i:02d}.takx"
                r = run("-e", "-x", "-p0", "-lossy0", "-c", "-tt", f"TITLE=HTAG_{i:02d}", "-q", wtmp, rev_src / rel)
                assert r.returncode == 0 and (rev_src / (rel + "c")).is_file(), r.stderr
                rev_meta.append((rel, "hybrid", p_pcm))
            elif kind_idx == 2:
                rel = f"{sub}/tm_{i:02d}.tak"
                r = run("-e", "-tak", "-p0", "-md5", "-tt", f"TITLE=TMTAG_{i:02d}", "-q", wtmp, rev_src / rel)
                assert r.returncode == 0, r.stderr
                rev_meta.append((rel, "tak_md5", p_pcm))
            else:
                rel = f"{sub}/tn_{i:02d}.tak"
                r = run("-e", "-tak", "-p0", "-tt", f"TITLE=TNTAG_{i:02d}", "-q", wtmp, rev_src / rel)
                assert r.returncode == 0, r.stderr
                rev_meta.append((rel, "tak_nomd5", p_pcm))

        check(
            run("-d", "-f=flac", "-q", rev_src, rev_flac).returncode == 0,
            "40 .takx/.takx+.takxc/.tak sources decoded to .flac",
        )
        check(
            run("-d", "-f=wav", "-q", rev_src, rev_wav).returncode == 0,
            "40 .takx/.takx+.takxc/.tak sources decoded to .wav",
        )

        # Mutate rev_src (same mutations verified against both rev_flac and rev_wav):
        # per group of 10:
        #   0: flip audio byte (keep mtime) -> damaged
        #   1: flip audio byte (new mtime) -> damaged (own check fails!)
        #   2: for takx: flip byte inside TagMeta -> damaged (CRC-32 covers tags!);
        #      for hybrid: flip byte in .takxc -> damaged;
        #      for tak_md5/tak_nomd5: flip byte in APEv2 tag -> changed_intact!
        #   3: for takx: validly rewrite tag via re-encode? Or copy/modify APE tag for tak -> changed_intact
        #      (for hybrid: delete .takxc -> damaged; for takx: leave unchanged)
        #   4: move file (and .takxc for hybrid) -> moved
        #   5: delete file (and .takxc for hybrid) -> gone
        #   6..9: unchanged (touch 6 to new mtime -> still unchanged)
        rev_want = SourceOracle()
        for g in range(4):
            base = g * 10
            for off in range(10):
                i = base + off
                rel, kind, _ = rev_meta[i]
                p = rev_src / rel
                if off in (0, 1):
                    data = p.read_bytes()
                    pos = find_tak_audio_offset(data) if kind.startswith("tak_") else find_takx_audio_offset(data)
                    flip_byte_in_file(p, pos, keep_mtime=(off == 0))
                    rev_want.damaged.add(rel)
                elif off == 2:
                    if kind == "takx":
                        data = p.read_bytes()
                        idx = data.find(f"XTAG_{i:02d}".encode())
                        assert idx > 0
                        flip_byte_in_file(p, idx, keep_mtime=True)
                        rev_want.damaged.add(rel)  # TAK-X TagMeta is CRC-32 protected
                    elif kind == "hybrid":
                        corr = rev_src / (rel + "c")
                        flip_byte_in_file(corr, len(corr.read_bytes()) // 2, keep_mtime=True)
                        rev_want.damaged.add(rel)
                    else:
                        data = p.read_bytes()
                        marker = f"TMTAG_{i:02d}".encode() if kind == "tak_md5" else f"TNTAG_{i:02d}".encode()
                        idx = data.find(marker)
                        assert idx > 0
                        flip_byte_in_file(p, idx, keep_mtime=True)
                        rev_want.changed_intact.add(rel)  # APEv2 tag is not covered by TAK CRC-24/MD5
                elif off == 3 and kind == "takx":
                    # Validly retagged .takx (valid CRC-32 + MD5, keeping mtime) -> changed, audio intact.
                    st_old = os.stat(p)
                    wtmp = tmp_chk / f"rev_{i}.wav"
                    r_retag = run("-e", "-x", "-p0", "-overwrite", "-tt", f"TITLE=RETAG_{i:02d}", "-q", wtmp, p)
                    assert r_retag.returncode == 0, r_retag.stderr
                    os.utime(p, ns=(st_old.st_atime_ns, st_old.st_mtime_ns))
                    rev_want.changed_intact.add(rel)
                elif off == 3 and kind == "hybrid":
                    (rev_src / (rel + "c")).unlink()
                    rev_want.damaged.add(rel)
                elif off == 4:
                    ext = p.suffix
                    new_rel = f"Moved_Rev/m_{i:02d}{ext}"
                    dst_p = rev_src / new_rel
                    dst_p.parent.mkdir(parents=True, exist_ok=True)
                    shutil.move(str(p), str(dst_p))
                    if kind == "hybrid":
                        shutil.move(str(rev_src / (rel + "c")), str(rev_src / (new_rel + "c")))
                    rev_want.moved[rel] = new_rel
                elif off == 5:
                    p.unlink()
                    if kind == "hybrid":
                        (rev_src / (rel + "c")).unlink()
                    rev_want.gone.add(rel)
                else:
                    if off == 6:
                        st = os.stat(p)
                        os.utime(p, ns=(st.st_atime_ns, st.st_mtime_ns + 5_000_000_000))
                    rev_want.unchanged.add(rel)

        for label, out_dir in ((".flac library", rev_flac), (".wav library", rev_wav)):
            r_rev = run("--verify", "--source", rev_src, out_dir)
            rrep = parse_verify_source_output(r_rev.stdout)
            check(
                r_rev.returncode == 1
                and set(rrep.damaged.keys()) == rev_want.damaged
                and rrep.changed_intact == rev_want.changed_intact
                and rrep.moved == rev_want.moved
                and rrep.gone == rev_want.gone,
                f"reverse direction ({label}) matches oracle",
                f"rc={r_rev.returncode}, dmg={set(rrep.damaged)^rev_want.damaged}, "
                f"intact={rrep.changed_intact^rev_want.changed_intact}, "
                f"moved={set(rrep.moved.items())^set(rev_want.moved.items())}, "
                f"gone={rrep.gone^rev_want.gone}",
            )
            # Hybrid damaged sources have a correction file: must NOT print -overwrite restore command in place.
            hybrid_dmg = [k for k in rev_want.damaged if "/h_" in k]
            check(
                all("correction file" in rrep.damaged[k] and k not in rrep.restore_cmds for k in hybrid_dmg),
                f"reverse direction ({label}) refuses in-place overwrite for hybrid sources with .takxc",
            )
            # Non-hybrid damaged .takx/.tak sources DO get a restore command.
            non_hyb_dmg = [k for k in rev_want.damaged if "/h_" not in k]
            check(
                all(k in rrep.restore_cmds for k in non_hyb_dmg),
                f"reverse direction ({label}) prints restore commands for damaged .takx/.tak sources",
            )
            if label == ".wav library":
                check(
                    all("tags are not in a .wav copy" in rrep.damaged[k] for k in non_hyb_dmg),
                    "reverse direction (.wav library) warns that tags are not in a .wav copy",
                )

        # 3b. Hybrid .takx/.takxc decoded with -noc, then both files renamed together -> reported as moved, not gone+new.
        noc_src = work / "noc_src"
        noc_lib = work / "noc_lib"
        noc_src.mkdir()
        noc_w = tmp_chk / "noc_in.wav"
        write_wav_16s(noc_w, make_pcm16_stereo(4096, 290))
        assert run("-e", "-x", "-p0", "-lossy0", "-c", "-q", noc_w, noc_src / "orig.takx").returncode == 0
        assert (noc_src / "orig.takxc").is_file()
        assert run("-d", "-noc", "-f=flac", "-q", noc_src, noc_lib).returncode == 0
        (noc_src / "orig.takx").rename(noc_src / "renamed.takx")
        (noc_src / "orig.takxc").rename(noc_src / "renamed.takxc")
        r_noc_mv = run("--verify", "--source", noc_src, noc_lib)
        noc_rep = parse_verify_source_output(r_noc_mv.stdout)
        check(
            r_noc_mv.returncode == 0
            and noc_rep.moved == {"orig.takx": "renamed.takx"}
            and not noc_rep.gone
            and noc_rep.summary == (1, 0, 0, 0, 1, 0, 0, 0),
            "-noc hybrid .takx/.takxc pair renamed together is matched as moved",
            f"rc={r_noc_mv.returncode}, moved={noc_rep.moved}, gone={noc_rep.gone}, sum={noc_rep.summary}",
        )

        # 3c. A .tak converted with -noc although its correction file lies beside it: the copy is lossy, and nothing in
        # it says so.
        noc_tak_src = work / "noc_tak_src"
        noc_tak_lib = work / "noc_tak_lib"
        noc_tak_src.mkdir()
        assert run("-e", "-tak", "-p0", "-lossy3", "-c", "-q", noc_w, noc_tak_src / "orig.tak").returncode == 0
        assert (noc_tak_src / "orig.takc").is_file()
        assert run("-d", "-noc", "-f=flac", "-q", noc_tak_src, noc_tak_lib).returncode == 0
        noc_tak = noc_tak_src / "orig.tak"
        flip_byte_in_file(noc_tak, find_tak_audio_offset(noc_tak.read_bytes()), keep_mtime=True)
        r_noc_tak = run("--verify", "--source", noc_tak_src, noc_tak_lib)
        nt_rep = parse_verify_source_output(r_noc_tak.stdout)
        check(
            r_noc_tak.returncode == 1
            and "does not hold the lossless audio" in nt_rep.damaged.get("orig.tak", "")
            and "orig.tak" not in nt_rep.restore_cmds,
            "a .tak converted with -noc does not claim that its copy holds the audio",
            f"rc={r_noc_tak.returncode}, dmg={nt_rep.damaged}, cmds={nt_rep.restore_cmds}",
        )

        # =====================================================================
        print("\n=== 4. Shell execution of printed restore commands (special chars & Japanese) ===")
        # =====================================================================
        sp_src = work / "sp_src"
        sp_dir = sp_src / "日本語 dir"
        sp_dir.mkdir(parents=True)
        # Tricky filename with space, single quote, $, &, and Japanese letters.
        tricky = "曲 a b'c$HOME&d"

        sp_pcm_map: dict[str, bytes] = {}
        for ext, fn in (
            (".wav", write_wav_16s),
            (".flac", None),
            (".aiff", write_aiff_16s),
            (".caf", write_caf_16s),
            (".au", write_au_16s),
        ):
            p = sp_dir / f"{tricky}{ext}"
            p_pcm = make_pcm16_stereo(2048, 300 + len(sp_pcm_map))
            sp_pcm_map[ext] = p_pcm
            if fn is not None:
                fn(p, p_pcm)
            else:
                write_flac_with_blocks(p, p_pcm, [("TITLE", "Special")], [], [])
        # Also test .w64 and .rf64 by decoding a temp .takx into them!
        for ext in (".w64", ".rf64"):
            p_pcm = make_pcm16_stereo(2048, 350 + len(sp_pcm_map))
            sp_pcm_map[ext] = p_pcm
            w0 = tmp_chk / f"mk_{ext[1:]}.wav"
            tx0 = tmp_chk / f"mk_{ext[1:]}.takx"
            write_wav_16s(w0, p_pcm)
            assert run("-e", "-x", "-p0", "-overwrite", "-q", w0, tx0).returncode == 0
            assert run("-d", "-overwrite", "-q", tx0, sp_dir / f"{tricky}{ext}").returncode == 0

        # Put each format in its own subfolder so output .takx names don't collide.
        sp_src2 = work / "sp_src2"
        sp_lib2 = work / "sp_lib2"
        orig_md5s: dict[str, str] = {}
        for ext, p_pcm in sp_pcm_map.items():
            sub = sp_src2 / f"sub_{ext[1:]}" / "日本語 dir"
            sub.mkdir(parents=True)
            dst = sub / f"{tricky}{ext}"
            shutil.copy2(sp_dir / f"{tricky}{ext}", dst)
            orig_md5s[f"sub_{ext[1:]}/日本語 dir/{tricky}{ext}"] = hashlib.md5(p_pcm).hexdigest()

        # Also add a non-writable format (.qoa) to verify decode-to-.flac restore command!
        qoa_pcm = make_pcm16_stereo(2048, 399)
        qoa_w = tmp_chk / "mk_qoa.wav"
        qoa_tx = tmp_chk / "mk_qoa.takx"
        write_wav_16s(qoa_w, qoa_pcm)
        assert run("-e", "-x", "-p0", "-overwrite", "-q", qoa_w, qoa_tx).returncode == 0
        qoa_sub = sp_src2 / "sub_qoa" / "日本語 dir"
        qoa_sub.mkdir(parents=True)
        qoa_file = qoa_sub / f"{tricky}.qoa"
        assert run("-d", "-overwrite", "-q", qoa_tx, qoa_file).returncode == 0
        qoa_rel = f"sub_qoa/日本語 dir/{tricky}.qoa"
        qoa_orig_md5 = decode_to_pcm_md5(takc, qoa_file, tmp_chk, "qoa_orig")

        check(run("-e", "-x", "-p0", "-q", sp_src2, sp_lib2).returncode == 0, "encoded special-char test files")

        # Damage every single file in sp_src2.
        for rel in list(orig_md5s.keys()) + [qoa_rel]:
            p = sp_src2 / rel
            if rel.endswith(".flac"):
                flip_byte_in_file(p, find_flac_audio_offset(p.read_bytes()), keep_mtime=True)
            else:
                flip_byte_in_file(p, len(p.read_bytes()) // 2, keep_mtime=True)

        r_sp = run("--verify", "--source", sp_src2, sp_lib2)
        sp_rep = parse_verify_source_output(r_sp.stdout)
        check(
            r_sp.returncode == 1 and len(sp_rep.restore_cmds) == len(orig_md5s) + 1,
            "printed restore commands for all special-char formats (incl. .qoa -> .flac)",
            f"rc={r_sp.returncode}, got {len(sp_rep.restore_cmds)}/{len(orig_md5s) + 1}",
        )
        check(
            "-f=flac" in sp_rep.restore_cmds.get(qoa_rel, "") and "-overwrite" not in sp_rep.restore_cmds.get(qoa_rel, ""),
            "other format (.qoa) prints non-overwriting decode-to-.flac restore command",
            sp_rep.restore_cmds.get(qoa_rel, ""),
        )

        # Execute EVERY printed restore command through the platform shell (cmd.exe / sh) and verify audio MD5!
        for rel, cmd in sp_rep.restore_cmds.items():
            rs = run_shell_command(cmd, takc_dir, work)
            check(
                rs.returncode == 0,
                f"shell restore succeeds for {Path(rel).suffix} with space/'/$/&/Japanese",
                f"cmd={cmd!r}, rc={rs.returncode}, stderr={rs.stderr.strip()[:200]!r}",
            )
            if rel == qoa_rel:
                restored_path = (sp_src2 / rel).with_suffix(".flac")
                got_md5 = decode_to_pcm_md5(takc, restored_path, tmp_chk, "rest_qoa")
                check(got_md5 == qoa_orig_md5, "restored .qoa -> .flac matches original audio MD5")
            else:
                got_md5 = decode_to_pcm_md5(takc, sp_src2 / rel, tmp_chk, f"rest_{Path(rel).suffix[1:]}")
                check(
                    got_md5 == orig_md5s[rel],
                    f"restored {Path(rel).suffix} matches original audio MD5",
                    f"got={got_md5}, want={orig_md5s[rel]}",
                )

        # Also test shell execution of reverse-direction restore commands (.takx and .tak with special chars)!
        sp_rev_src = work / "sp_rev_src"
        sp_rev_lib = work / "sp_rev_lib"
        (sp_rev_src / "日本語 dir").mkdir(parents=True)
        rev_sp_pcm_x = make_pcm16_stereo(2048, 401)
        rev_sp_pcm_t = make_pcm16_stereo(2048, 402)
        wx = tmp_chk / "spx.wav"
        wt = tmp_chk / "spt.wav"
        write_wav_16s(wx, rev_sp_pcm_x)
        write_wav_16s(wt, rev_sp_pcm_t)
        rel_x = f"日本語 dir/{tricky}_x.takx"
        rel_t = f"日本語 dir/{tricky}_t.tak"
        assert run("-e", "-x", "-p0", "-q", wx, sp_rev_src / rel_x).returncode == 0
        assert run("-e", "-tak", "-p0", "-md5", "-q", wt, sp_rev_src / rel_t).returncode == 0
        assert run("-d", "-f=flac", "-q", sp_rev_src, sp_rev_lib).returncode == 0
        flip_byte_in_file(sp_rev_src / rel_x, find_takx_audio_offset((sp_rev_src / rel_x).read_bytes()), True)
        flip_byte_in_file(sp_rev_src / rel_t, find_tak_audio_offset((sp_rev_src / rel_t).read_bytes()), True)
        r_sprev = run("--verify", "--source", sp_rev_src, sp_rev_lib)
        sprev_rep = parse_verify_source_output(r_sprev.stdout)
        for rel, want_pcm in ((rel_x, rev_sp_pcm_x), (rel_t, rev_sp_pcm_t)):
            cmd = sprev_rep.restore_cmds.get(rel, "")
            check(bool(cmd), f"reverse special-char restore command printed for {Path(rel).suffix}")
            rs = run_shell_command(cmd, takc_dir, work)
            check(
                rs.returncode == 0
                and decode_to_pcm_md5(takc, sp_rev_src / rel, tmp_chk, f"revsp_{Path(rel).suffix[1:]}")
                == hashlib.md5(want_pcm).hexdigest(),
                f"shell reverse restore for {Path(rel).suffix} matches original audio MD5",
                f"cmd={cmd!r}, rc={rs.returncode}, stderr={rs.stderr.strip()[:200]!r}",
            )

        # 4b. POSIX symlink + ".." in --source and library paths must keep OS semantics (not lexically_normal()).
        if os.name != "nt":
            sym_arch_deep = work / "sym_archive" / "deep"
            sym_arch_music = work / "sym_archive" / "music"
            sym_data_music = work / "sym_data" / "music"
            sym_lib_real = work / "sym_archive" / "lib"
            sym_data_lib = work / "sym_data" / "lib"
            for d in (sym_arch_deep, sym_arch_music, sym_data_music, sym_lib_real, sym_data_lib):
                d.mkdir(parents=True)
            sym_link = work / "sym_data" / "link"
            sym_link.symlink_to(sym_arch_deep)
            sym_orig_pcm = make_pcm16_stereo(2048, 411)
            write_wav_16s(sym_arch_music / "track.wav", sym_orig_pcm)
            sentinel_bytes = b"UNRELATED_SENTINEL_DO_NOT_OVERWRITE"
            (sym_data_music / "track.wav").write_bytes(sentinel_bytes)
            sym_src_arg = str(sym_link / ".." / "music")
            sym_lib_arg = str(sym_link / ".." / "lib")
            assert run("-e", "-x", "-p0", "-q", sym_src_arg, sym_lib_arg).returncode == 0
            flip_byte_in_file(sym_arch_music / "track.wav", 100, keep_mtime=True)
            r_sym = run("--verify", "--source", sym_src_arg, sym_lib_arg)
            sym_rep = parse_verify_source_output(r_sym.stdout)
            sym_cmd = sym_rep.restore_cmds.get("track.wav", "")
            check(bool(sym_cmd), "symlink+.. restore command printed")
            if sym_cmd:
                rs_sym = run_shell_command(sym_cmd, takc_dir, work)
                check(
                    rs_sym.returncode == 0
                    and decode_to_pcm_md5(takc, sym_arch_music / "track.wav", tmp_chk, "sym_rest")
                    == hashlib.md5(sym_orig_pcm).hexdigest()
                    and (sym_data_music / "track.wav").read_bytes() == sentinel_bytes,
                    "symlink+.. restore command restores real original without overwriting lexical neighbor",
                    f"cmd={sym_cmd!r}, rc={rs_sym.returncode}, stderr={rs_sym.stderr.strip()[:200]!r}",
                )

        # =====================================================================
        print("\n=== 5. Edge cases: copy checks, moved <music>, old 2.14.0 record, unreadable, Ctrl+C, CLI errors ===")
        # =====================================================================
        # 5a. Copy damaged (modified .takx) -> must NOT say copy holds audio, no restore command, exit 1.
        ec_src = work / "ec_src"
        ec_lib = work / "ec_lib"
        ec_src.mkdir()
        write_wav_16s(ec_src / "a.wav", make_pcm16_stereo(2048, 501))
        assert run("-e", "-x", "-p0", "-q", ec_src, ec_lib).returncode == 0
        flip_byte_in_file(ec_src / "a.wav", 100, keep_mtime=True)
        flip_byte_in_file(ec_lib / "a.takx", 40, keep_mtime=True)
        r_badcopy = run("--verify", "--source", ec_src, ec_lib)
        bc_rep = parse_verify_source_output(r_badcopy.stdout)
        check(
            r_badcopy.returncode == 1
            and "a.wav" in bc_rep.damaged
            and "copy still holds the audio" not in bc_rep.damaged["a.wav"]
            and "a.wav" not in bc_rep.restore_cmds,
            "damaged copy is detected and prints no restore command",
            bc_rep.damaged.get("a.wav", ""),
        )

        # 5b. Lossy .takx copy -> must NOT say copy holds lossless audio, no restore command.
        lossy_src = work / "lossy_src"
        lossy_lib = work / "lossy_lib"
        lossy_src.mkdir()
        write_wav_16s(lossy_src / "l.wav", make_pcm16_stereo(2048, 502))
        assert run("-e", "-x", "-lossy2", "-q", lossy_src, lossy_lib).returncode == 0
        flip_byte_in_file(lossy_src / "l.wav", 100, keep_mtime=True)
        r_lossy = run("--verify", "--source", lossy_src, lossy_lib)
        lo_rep = parse_verify_source_output(r_lossy.stdout)
        check(
            r_lossy.returncode == 1
            and "l.wav" in lo_rep.damaged
            and "lossy" in lo_rep.damaged["l.wav"].lower()
            and "copy still holds the audio" not in lo_rep.damaged["l.wav"]
            and "l.wav" not in lo_rep.restore_cmds,
            "lossy .takx copy does not claim to hold lossless audio",
            lo_rep.damaged.get("l.wav", ""),
        )

        # 5c. Bit-depth mismatch (--pcm-bits=16 from 24-bit WAV) -> must NOT say copy holds audio.
        bits_src = work / "bits_src"
        bits_lib = work / "bits_lib"
        bits_src.mkdir()
        write_wav_24s(bits_src / "hi.wav", 2048, 503)
        assert run("-e", "-x", "-p0", "--pcm-bits=16", "-q", bits_src, bits_lib).returncode == 0
        flip_byte_in_file(bits_src / "hi.wav", 100, keep_mtime=True)
        r_bits = run("--verify", "--source", bits_src, bits_lib)
        bi_rep = parse_verify_source_output(r_bits.stdout)
        check(
            r_bits.returncode == 1
            and "hi.wav" in bi_rep.damaged
            and "different audio format" in bi_rep.damaged["hi.wav"]
            and "hi.wav" not in bi_rep.restore_cmds,
            "copy with different bit depth (--pcm-bits=16 vs 24-bit source) does not claim to hold audio",
            bi_rep.damaged.get("hi.wav", ""),
        )

        # 5d. Moved <music> folder -> uses lines whose source exists there and says so.
        mv_src = work / "mv_src"
        mv_lib = work / "mv_lib"
        mv_src.mkdir()
        write_wav_16s(mv_src / "one.wav", make_pcm16_stereo(2048, 504))
        write_wav_16s(mv_src / "two.wav", make_pcm16_stereo(2048, 505))
        assert run("-e", "-x", "-p0", "-q", mv_src, mv_lib).returncode == 0
        mv_src_moved = work / "mv_src_elsewhere"
        shutil.move(str(mv_src), str(mv_src_moved))
        r_mv = run("--verify", "--source", mv_src_moved, mv_lib)
        mv_rep = parse_verify_source_output(r_mv.stdout)
        check(
            r_mv.returncode == 0
            and "another path" in r_mv.stdout
            and mv_rep.summary == (2, 2, 0, 0, 0, 0, 0, 0),
            "moved <music> folder falls back to sources found there and says so",
            f"rc={r_mv.returncode}, out={r_mv.stdout.strip()[:200]!r}",
        )
        # Completely unrelated folder with no matching files -> exit 1.
        empty_other = work / "unrelated_music"
        empty_other.mkdir()
        write_wav_16s(empty_other / "stranger.wav", make_pcm16_stereo(2048, 506))
        r_unrel = run("--verify", "--source", empty_other, mv_lib)
        check(r_unrel.returncode == 1, "unrelated <music> with no matching record exits 1")

        # 5e. 2.14.0-style record (entry lines only, no 12-field content line) -> counted as "not recorded" + hint.
        old_src = work / "old_src"
        old_lib = work / "old_lib"
        old_src.mkdir()
        write_wav_16s(old_src / "legacy.wav", make_pcm16_stereo(2048, 507))
        assert run("-e", "-x", "-p0", "-q", old_src, old_lib).returncode == 0
        rec_lines = (old_lib / RECORD).read_text(encoding="utf-8").splitlines()
        # Drop the 12-field content lines (leaving header + 9-field 2.14.0 lines).
        old_only = [rec_lines[0]] + [ln for ln in rec_lines[1:] if ln.count("\t") != 11]
        (old_lib / RECORD).write_text("\n".join(old_only) + "\n", encoding="utf-8")
        r_old = run("--verify", "--source", old_src, old_lib)
        old_rep = parse_verify_source_output(r_old.stdout)
        check(
            r_old.returncode == 0
            and old_rep.summary == (0, 0, 0, 0, 0, 0, 0, 1)
            and "--record" in r_old.stdout
            and "-overwrite" not in r_old.stdout,
            "2.14.0-style lines count as 'not recorded', and the command that records them is printed",
            f"rc={r_old.returncode}, sum={old_rep.summary}, out={r_old.stdout.strip()[:250]!r}",
        )

        # 5f. A source that cannot be opened is not called damaged (POSIX non-root).
        if os.name != "nt" and os.geteuid() != 0:
            unr_src = work / "unr_src"
            unr_lib = work / "unr_lib"
            unr_src.mkdir()
            up = unr_src / "faildisk.wav"
            write_wav_16s(up, make_pcm16_stereo(2048, 508))
            assert run("-e", "-x", "-p0", "-q", unr_src, unr_lib).returncode == 0
            os.chmod(up, 0)
            try:
                r_unr = run("--verify", "--source", unr_src, unr_lib)
                unr_rep = parse_verify_source_output(r_unr.stdout)
                check(
                    r_unr.returncode == 1
                    and not unr_rep.damaged
                    and not unr_rep.restore_cmds
                    and "Not checked: faildisk.wav" in r_unr.stdout,
                    "a source that cannot be opened is named and not called damaged",
                    f"rc={r_unr.returncode}, out={r_unr.stdout[-300:]!r}",
                )
            finally:
                os.chmod(up, stat.S_IRUSR | stat.S_IWUSR)

        # 5g. Ctrl+C (simulated via TAKC_TEST_STOP=interrupt:1) is NOT reported as damage, exits 1.
        r_int = run("--verify", "--source", mv_src_moved, mv_lib, stop="interrupt:1")
        int_rep = parse_verify_source_output(r_int.stdout)
        check(
            r_int.returncode == 1 and not int_rep.damaged and "Interrupted:" in r_int.stderr,
            "Ctrl+C exits 1 and reports interruption without falsely reporting damage",
            f"rc={r_int.returncode}, dmg={int_rep.damaged}, err={r_int.stderr.strip()[:160]!r}",
        )

        # 5h. Missing / damaged record -> exit 1.
        no_rec = work / "no_rec_lib"
        no_rec.mkdir()
        check(run("--verify", "--source", mv_src_moved, no_rec).returncode == 1, "missing record exits 1")
        (no_rec / RECORD).write_text("CORRUPT_HEADER\n", encoding="utf-8")
        check(run("--verify", "--source", mv_src_moved, no_rec).returncode == 1, "damaged record exits 1")

        # 5i. Refused CLI option combinations.
        single_file = mv_src_moved / "one.wav"
        for bad_args, label in (
            (["--source", mv_src_moved, mv_lib], "--source without --verify"),
            (["--verify", "-t", "--source", mv_src_moved, mv_lib], "--verify --source with -t"),
            (["--verify", "-c", "--source", mv_src_moved, mv_lib], "--verify --source with -c"),
            (["--verify", "-noc", "--source", mv_src_moved, mv_lib], "--verify --source with -noc"),
            (["--verify", "--source", mv_src_moved, single_file], "--verify --source with file library"),
            (["--verify", "--source", single_file, mv_lib], "--verify --source with file source"),
            (["--verify", "--source", mv_src_moved, "-"], "--verify --source with stdin"),
            (["--verify", "--source="], "--source= with empty path"),
            (["--verify", "--source"], "--source without value"),
            (["-e", "--source", mv_src_moved, mv_lib], "-e with --source"),
            (["-d", "--source", mv_src_moved, mv_lib], "-d with --source"),
        ):
            rb = run(*bad_args)
            check(rb.returncode == 1, f"refused: {label}", f"rc={rb.returncode}")

        # 5j. Truncated FLAC with all-zero optional STREAMINFO MD5 cut on a frame boundary -> reported as Damaged.
        zf_src = work / "zf_src"
        zf_lib = work / "zf_lib"
        zf_src.mkdir()
        zf_pcm = make_pcm16_stereo(8192, 555)
        zf_path = zf_src / "zero_md5.flac"
        write_flac_with_blocks(zf_path, zf_pcm, [("TITLE", "TwoFrames")], [], [])
        # Zero out the 16-byte STREAMINFO MD5 (bytes 26..42 of standard fLaC + STREAMINFO).
        raw_fl = bytearray(zf_path.read_bytes())
        assert raw_fl[:4] == b"fLaC" and (raw_fl[4] & 0x7F) == 0
        raw_fl[26:42] = b"\x00" * 16
        zf_path.write_bytes(bytes(raw_fl))
        assert run("-e", "-x", "-p0", "-q", zf_src, zf_lib).returncode == 0
        good_zf_out = (zf_lib / "zero_md5.takx").read_bytes()
        # Locate the second FLAC frame sync (0xFF 0xF8) past metadata blocks and truncate there.
        pos = 4
        while pos + 4 <= len(raw_fl):
            is_last = (raw_fl[pos] & 0x80) != 0
            blen = (raw_fl[pos + 1] << 16) | (raw_fl[pos + 2] << 8) | raw_fl[pos + 3]
            pos += 4 + blen
            if is_last:
                break
        second_sync = raw_fl.find(b"\xff\xf8", pos + 4)
        assert second_sync > pos, f"could not find second FLAC frame sync past {pos}"
        zf_path.write_bytes(bytes(raw_fl[:second_sync]))
        r_zf = run("--verify", "--source", zf_src, zf_lib)
        zf_rep = parse_verify_source_output(r_zf.stdout)
        check(
            r_zf.returncode == 1
            and "zero_md5.flac" in zf_rep.damaged
            and "zero_md5.flac" not in zf_rep.changed_intact
            and "zero_md5.flac" in zf_rep.restore_cmds,
            "frame-boundary-truncated zero-MD5 .flac is reported as damaged with restore command",
            f"rc={r_zf.returncode}, dmg={zf_rep.damaged}, intact={zf_rep.changed_intact}",
        )
        r_zf_conv = run("-e", "-x", "-p1", "-q", zf_src, zf_lib)
        check(
            r_zf_conv.returncode == 1 and (zf_lib / "zero_md5.takx").read_bytes() == good_zf_out,
            "re-converting frame-boundary-truncated zero-MD5 .flac keeps existing good copy",
            f"rc={r_zf_conv.returncode}",
        )

        # 5k. --dry-run on a .flac with metadata & declared sample total stays header-only (does not fail on
        # damage in a later audio frame, while the real conversion still rejects the damaged .flac).
        dr_src = work / "dr_flac_src"
        dr_lib = work / "dr_flac_lib"
        dr_src.mkdir()
        dr_path = dr_src / "later_corrupt.flac"
        write_flac_with_blocks(dr_path, make_pcm16_stereo(8192, 777), [("TITLE", "DryProbe")], [], [])
        flip_byte_in_file(dr_path, find_flac_audio_offset(dr_path.read_bytes()), keep_mtime=False)
        r_dr = run("-e", "-x", "-p0", "--dry-run", dr_src, dr_lib)
        check(
            r_dr.returncode == 0
            and "Files: 1 total (1 to convert, 0 to skip, 0 to fail)" in r_dr.stdout
            and not dr_lib.exists(),
            "--dry-run on .flac with metadata and later audio corruption stays header-only",
            f"rc={r_dr.returncode}, out={r_dr.stdout.strip()[:200]!r}, err={r_dr.stderr.strip()[:200]!r}",
        )
        r_dr_real = run("-e", "-x", "-p0", "-q", dr_src, dr_lib)
        check(
            r_dr_real.returncode == 1 and not (dr_lib / "later_corrupt.takx").exists(),
            "real conversion still rejects .flac with later audio corruption",
            f"rc={r_dr_real.returncode}",
        )

        # 5l. What the copy holds, when the original was edited before it was damaged or its header is damaged.
        ed_src = work / "ed_src"
        ed_lib = work / "ed_lib"
        ed_src.mkdir()
        ed_pcm = {n: make_pcm16_stereo(4096, 800 + i) for i, n in enumerate(("edited", "riff", "chans", "form", "mark"))}
        write_flac_with_blocks(ed_src / "edited.flac", ed_pcm["edited"], [("TITLE", "Before")], [], [])
        write_wav_16s(ed_src / "riff.wav", ed_pcm["riff"])
        write_wav_16s(ed_src / "chans.wav", ed_pcm["chans"])
        write_aiff_16s(ed_src / "form.aiff", ed_pcm["form"])
        write_flac_with_blocks(ed_src / "mark.flac", ed_pcm["mark"], [("TITLE", "Mark")], [], [])
        assert run("-e", "-x", "-p0", "-q", ed_src, ed_lib).returncode == 0
        whole_wavs = {n: (ed_src / n).read_bytes() for n in ("riff.wav", "chans.wav")}

        edited = ed_src / "edited.flac"
        write_flac_with_blocks(edited, make_pcm16_stereo(4096, 899), [("TITLE", "After")], [], [])
        flip_byte_in_file(edited, find_flac_audio_offset(edited.read_bytes()), keep_mtime=False)
        edited_bytes = edited.read_bytes()
        for name, offset in (("riff.wav", 0), ("chans.wav", 22), ("form.aiff", 0), ("mark.flac", 0)):
            flip_byte_in_file(ed_src / name, offset, keep_mtime=True)
        r_ed = run("--verify", "--source", ed_src, ed_lib)
        ed_rep = parse_verify_source_output(r_ed.stdout)
        check(
            r_ed.returncode == 1 and set(ed_rep.damaged) == set(ed_rep.restore_cmds) == {p.name for p in ed_src.iterdir()},
            "an edited original and four damaged headers are all named with a command",
            f"rc={r_ed.returncode}, dmg={ed_rep.damaged}, cmds={ed_rep.restore_cmds}",
        )
        check(
            "copy holds the audio as it was at the last conversion" in ed_rep.damaged.get("edited.flac", "")
            and "still holds" not in ed_rep.damaged.get("edited.flac", ""),
            "an original edited before it was damaged is not said to be in the copy",
            ed_rep.damaged.get("edited.flac", ""),
        )
        for name in whole_wavs:
            check(
                "copy still holds the audio" in ed_rep.damaged.get(name, "")
                and "cannot be read" not in ed_rep.damaged[name].split("copy", 1)[1]
                and " -overwrite " in ed_rep.restore_cmds.get(name, ""),
                f"the copy of {name} with a damaged header gives back the recorded file",
                ed_rep.damaged.get(name, ""),
            )
        for name in ("form.aiff", "mark.flac"):
            check(
                "44100 Hz" in ed_rep.damaged.get(name, "")
                and "the original's format cannot be read" in ed_rep.damaged[name]
                and " -overwrite " not in ed_rep.restore_cmds.get(name, " -overwrite "),
                f"{name} with a damaged header names the format of the copy and keeps the original",
                ed_rep.damaged.get(name, ""),
            )
        before = {p.name: p.read_bytes() for p in ed_src.iterdir()}
        for name, cmd in ed_rep.restore_cmds.items():
            rs = run_shell_command(cmd, takc_dir, work)
            check(rs.returncode == 0, f"the command for {name} works", f"cmd={cmd!r}, err={rs.stderr.strip()[:200]!r}")
        check(
            all((ed_src / n).read_bytes() == b for n, b in whole_wavs.items()),
            "both .wav files with a damaged header are back, byte for byte",
        )
        for name in ("edited.flac", "form.aiff", "mark.flac"):
            beside = (ed_src / name).with_suffix(f".restored{Path(name).suffix}")
            check(
                (ed_src / name).read_bytes() == before[name]
                and beside.is_file()
                and decode_to_pcm_md5(takc, beside, tmp_chk, f"ed_{Path(name).stem}")
                == hashlib.md5(ed_pcm[Path(name).stem]).hexdigest(),
                f"{name} is untouched and its audio of the last conversion lies beside it",
            )
        assert edited.read_bytes() == edited_bytes

        # =====================================================================
        print("\n=== 9. Damaged or edited? A new date, the same size, and no checks in the format ===")
        # =====================================================================
        de_src = work / "de_src"
        de_lib = work / "de_lib"
        second = 44100 * 4
        de_pcm = make_pcm16_stereo(2 * 44100, 77)
        quieter = b"".join(struct.pack("<h", v // 2) for (v,) in struct.iter_unpack("<h", de_pcm))
        de_writers = {"wav": write_wav_16s, "aiff": write_aiff_16s, "caf": write_caf_16s, "au": write_au_16s}

        def with_note(path: Path, note: bytes) -> None:
            """Adds a chunk after the audio of a .wav or .aiff file."""
            order = "little" if path.suffix == ".wav" else "big"
            head = b"note" if path.suffix == ".wav" else b"ANNO"
            data = path.read_bytes() + head + len(note).to_bytes(4, order) + note
            path.write_bytes(data[:4] + (len(data) - 8).to_bytes(4, order) + data[8:])

        def files_of(root: Path) -> dict[str, bytes]:
            return {p.relative_to(root).as_posix(): p.read_bytes() for p in root.rglob("*") if p.is_file() and p.name != RECORD}

        for ext, write in de_writers.items():
            (de_src / ext).mkdir(parents=True)
            for name in ("flipped", "zeroed", "quieter", "shifted", "cut", "touched"):
                write(de_src / f"{ext}/{name}.{ext}", de_pcm)
            write(de_src / f"{ext}/short.{ext}", de_pcm[:400])
        for ext in ("wav", "aiff"):
            de_writers[ext](de_src / f"{ext}/tagged.{ext}", de_pcm)
            with_note(de_src / f"{ext}/tagged.{ext}", b"first take")
        write_wav_16s(de_src / "wav/rate.wav", de_pcm)
        assert run("-e", "-x", "-p0", "-q", de_src, de_lib).returncode == 0
        de_good = files_of(de_src)
        de_copies = files_of(de_lib)

        de_damaged: dict[str, str] = {}
        de_changed: dict[str, str] = {}
        for ext, write in de_writers.items():
            for name, pcm, why in (
                ("quieter", quieter, "of 88200 samples differ, from 0:00.000 to 0:01.999"),
                ("shifted", de_pcm[: second // 2] + de_pcm[second:] + bytes(second // 2),
                 "of 88200 samples differ, from 0:00.500 to 0:01.999"),
                ("cut", de_pcm[:second], "changed since the conversion; convert it again"),
                ("short", quieter[:400], "of 100 samples differ, from 0:00.000 to 0:00.002"),
            ):
                path = de_src / f"{ext}/{name}.{ext}"
                times = path.stat()
                write(path, pcm)
                os.utime(path, ns=(times.st_atime_ns, times.st_mtime_ns + 5_000_000_000))
                de_changed[f"{ext}/{name}.{ext}"] = why
            flipped, zeroed, touched = (f"{ext}/{name}.{ext}" for name in ("flipped", "zeroed", "touched"))
            middle = len(de_good[flipped]) - len(de_pcm) + second
            for byte in (0, 401, 902):
                edit_file(de_src / flipped, middle + byte, bytes([de_good[flipped][middle + byte] ^ 0x20]))
            edit_file(de_src / zeroed, middle, bytes(4096))
            edit_file(de_src / touched, 0, de_good[touched][:1])
            de_damaged[flipped] = "3 of 88200 samples differ, from 0:01.000 to 0:01.005"
            de_damaged[zeroed] = "1024 of 88200 samples differ, from 0:01.000 to 0:01.023"
        for tagged in ("wav/tagged.wav", "aiff/tagged.aiff"):
            edit_file(de_src / tagged, de_good[tagged].index(b"first take"), b"other take")
            de_changed[tagged] = "but not its audio"
        edit_file(de_src / "wav/rate.wav", 24, (48000).to_bytes(4, "little"))
        de_damaged["wav/rate.wav"] = (
            "it has 88200 samples of 16-bit 48000 Hz 2 ch, and its copy 88200 of 16-bit 44100 Hz 2 ch, although no sample differs"
        )
        de_edited = files_of(de_src)

        def lines_of(stdout: str, word: str) -> dict[str, str]:
            found = (ln[len(word) + 2 :].partition(" (") for ln in stdout.splitlines() if ln.startswith(word + ": "))
            return {norm_rel(name): why.removesuffix(")") for name, _, why in found}

        def as_wanted(got: dict[str, str], want: dict[str, str]) -> bool:
            return got.keys() == want.keys() and all(want[k] in got[k] for k in want)

        r_de = run("--verify", "--source", de_src, de_lib)
        check(
            r_de.returncode == 1 and as_wanted(lines_of(r_de.stdout, "Damaged"), de_damaged),
            "flipped bytes, a zeroed block of 4 KiB and a new sample rate are damage, with how much differs and where",
            f"rc={r_de.returncode}, {lines_of(r_de.stdout, 'Damaged')}",
        )
        check(
            as_wanted(lines_of(r_de.stdout, "Changed"), de_changed),
            "a new volume, a shift, a cut and new tags are edits; a new date alone is nothing",
            f"{lines_of(r_de.stdout, 'Changed')}",
        )
        r_de = run("--verify", "--source", de_src, "--restore", de_lib)
        de_not = lines_of(r_de.stdout, "Damaged")
        check(
            r_de.returncode == 1
            and de_not.keys() == de_damaged.keys()
            and all(
                ("a different audio format" if "/rate" in name else "not restored: its date or size is not the recorded one")
                in why
                for name, why in de_not.items()
            )
            and files_of(de_src) == de_edited,
            "--restore leaves all of them alone",
            f"rc={r_de.returncode}, {de_not}",
        )
        cmd = parse_verify_source_output(r_de.stdout).restore_cmds.get("wav/zeroed.wav", "")
        rs = run_shell_command(cmd, takc_dir, work)
        beside = de_src / "wav/zeroed.restored.wav"
        check(
            rs.returncode == 0 and beside.is_file() and beside.read_bytes() == de_good["wav/zeroed.wav"],
            "the printed command writes the original beside the damaged .wav",
            f"cmd={cmd!r}, err={rs.stderr.strip()[:200]!r}",
        )
        beside.unlink(missing_ok=True)

        n_all, n_kept = len(de_good), len(de_damaged)
        for label, r in (
            ("--dry-run", run("-e", "-x", "-p0", "--dry-run", de_src, de_lib)),
            ("a conversion", run("-e", "-x", "-p0", "-q", de_src, de_lib)),
        ):
            errors = [ln for ln in r.stderr.splitlines() if "kept existing output" in ln]
            count = f"({n_all - n_kept} to convert, 0 to skip, {n_kept} to fail)" if label == "--dry-run" else (
                f"({n_all - n_kept} converted, 0 skipped, {n_kept} failed)"
            )
            check(
                r.returncode == 1
                and count in r.stdout
                and len(errors) == n_kept
                and all(any(name in norm_rel(ln) and why in ln for ln in errors) for name, why in de_damaged.items()),
                f"{label} names the {n_kept} files whose good copy stays, and takes all others",
                f"rc={r.returncode}, out={r.stdout[-300:]!r}, err={r.stderr.strip()[-600:]!r}",
            )
        de_now = files_of(de_lib)
        kept_copies = {Path(name).with_suffix(".takx").as_posix() for name in de_damaged}
        check(
            de_now.keys() == de_copies.keys()
            and all(de_now[c] == de_copies[c] for c in kept_copies)
            and all(de_now[c] != de_copies[c] for c in de_now if Path(c).stem in ("quieter", "shifted", "cut", "short")),
            "their copies are as before, and those of the edited files are new",
            f"{sorted(c for c in de_now if de_now[c] == de_copies[c])}",
        )
        check(
            decode_to_pcm_md5(takc, de_lib / "au/quieter.takx", tmp_chk, "de_quieter") == hashlib.md5(quieter).hexdigest(),
            "a new volume is in the new copy",
        )

        # The two ways that the message names to convert one of them all the same.
        (de_lib / "au/zeroed.takx").unlink()
        r_de = run("-e", "-x", "-p0", "-q", de_src, de_lib)
        check(
            r_de.returncode == 1
            and parse_summary(r_de.stdout)[:4] == (n_all, 1, n_all - n_kept, n_kept - 1)
            and (de_lib / "au/zeroed.takx").read_bytes() != de_copies["au/zeroed.takx"],
            "without the old copy, the file is converted",
            f"rc={r_de.returncode}, {parse_summary(r_de.stdout)[:4]}",
        )
        r_de = run("-e", "-x", "-p0", "-overwrite", "-q", de_src, de_lib)
        check(
            r_de.returncode == 0 and run("--verify", "--source", de_src, de_lib).returncode == 0,
            "-overwrite converts all of them",
            f"rc={r_de.returncode}, err={r_de.stderr.strip()[:300]!r}",
        )

        # A copy made with --pcm-bits never has the samples of the original as they are.
        for bits, write in (("24", write_wav_16s), ("16", lambda path, _: write_wav_24s(path, 2 * 44100, 78))):
            wi_src = work / f"to_{bits}"
            wi_lib = work / f"to_{bits}_lib"
            wi_src.mkdir()
            # Other values in the fields of the header: sample rate, channels, width, and bytes of audio
            width = 48 // int(bits)
            headers = {
                "rate": {24: (48000).to_bytes(4, "little")},
                "mono": {22: b"\x01\0", 32: bytes([width, 0])},
                "width": {32: b"\x02\0", 34: b"\x08\0"},
                "align": {32: b"\x02\0"},
                "short": {40: (width * 2 * 60000).to_bytes(4, "little")},
            }
            for name in ("tagged", "flipped", "edited", "long", *headers):
                write(wi_src / f"{name}.wav", de_pcm)
            write_wav_16s(wi_src / "silent.wav", bytes(len(de_pcm)))
            # Faint noise in place of silence. Read as floating point, it would be silence, too.
            n_wide = 20000
            as_int32 = b"fmt \x10\0\0\0\x01\0\x02\0" + struct.pack("<IIHH", 44100, 44100 * 8, 8, 32)
            for name, wide in (
                ("noise16", None),
                ("noise32", bytes(n_wide * 8)),
                ("float", b"".join((i * 70001 % 2**32).to_bytes(4, "little") for i in range(n_wide * 2))),
            ):
                if wide is None:
                    write_wav_16s(wi_src / f"{name}.wav", bytes(len(de_pcm)))
                else:
                    data = b"WAVE" + as_int32 + b"data" + len(wide).to_bytes(4, "little") + wide
                    (wi_src / f"{name}.wav").write_bytes(b"RIFF" + len(data).to_bytes(4, "little") + data)
            for name in ("tagged", "silent"):
                with_note(wi_src / f"{name}.wav", b"first take")
            for name in ("narrow", "single"):
                write_aiff_16s(wi_src / f"{name}.aiff", de_pcm)
            # Written in blocks of 512 bytes, the last one with padding
            write_aiff_16s(wi_src / "padded.aiff", de_pcm)
            data = (wi_src / "padded.aiff").read_bytes()
            ssnd = data.index(b"SSND")
            padding = -len(de_pcm) % 512
            head = struct.pack(">III", 8 + len(de_pcm) + padding, 0, 512)
            (wi_src / "padded.aiff").write_bytes(data[: ssnd + 4] + head + data[ssnd + 16 :] + bytes(padding))
            with_note(wi_src / "padded.aiff", b"first take")
            # A program that wrote to a stream did not know the length.
            data = (wi_src / "long.wav").read_bytes()
            data = data[:12] + b"note\x0a\0\0\0first take" + data[12:40] + b"\xff" * 4 + data[44:]
            (wi_src / "open.wav").write_bytes(data[:4] + b"\xff" * 4 + data[8:])
            assert run("-e", "-x", "-p0", "-q", f"--pcm-bits={bits}", wi_src, wi_lib).returncode == 0
            wi_copy = (wi_lib / "flipped.takx").read_bytes()
            headers["float"] = {20: b"\x03\0"}
            headers["long"] = {40: (width * 2 * 88200 + 4).to_bytes(4, "little")}
            wi_copies = {name: (wi_lib / f"{name}.takx").read_bytes() for name in headers}
            for name in ("tagged.wav", "silent.wav", "open.wav", "padded.aiff"):
                edit_file(wi_src / name, (wi_src / name).read_bytes().index(b"first take"), b"other take")
            whole = (wi_src / "flipped.wav").read_bytes()
            middle = 44 + (len(whole) - 44) // 2
            edit_file(wi_src / "flipped.wav", middle + 5, bytes([whole[middle + 5] ^ 0x40]))
            edit_file(wi_src / "edited.wav", 44, bytes((len(whole) - 44) // 4 * 3))
            noise = bytearray(struct.pack("<h", 1) * (len(de_pcm) // 2))
            noise[40000:40004] = struct.pack("<hh", 0, 16384)
            edit_file(wi_src / "noise16.wav", 44, bytes(noise))
            noise = bytearray(struct.pack("<i", 70000) * (n_wide * 2))
            noise[40000:40004] = struct.pack("<i", 0x3F000000)
            edit_file(wi_src / "noise32.wav", 44, bytes(noise))
            for name, fields in headers.items():
                for at, value in fields.items():
                    edit_file(wi_src / f"{name}.wav", at, value)
            # Its header gives the number of samples, too, so another width or number of channels leaves some over.
            comm = (wi_src / "narrow.aiff").read_bytes().index(b"COMM") + 8
            edit_file(wi_src / "narrow.aiff", comm + 6, b"\0\x08")
            edit_file(wi_src / "single.aiff", comm, b"\0\x01")
            aiff_copies = {name: (wi_lib / f"{name}.takx").read_bytes() for name in ("narrow", "single")}
            r_wi = run("--verify", "--source", wi_src, wi_lib)
            check(
                r_wi.returncode == 1
                and as_wanted(
                    lines_of(r_wi.stdout, "Changed"),
                    {
                        "tagged.wav": "but not its audio",
                        "silent.wav": "but not its audio",
                        "open.wav": "but not its audio",
                        "padded.aiff": "but not its audio",
                        "edited.wav": "of 88200 samples differ, from 0:00.000 to 0:01.499",
                        "noise16.wav": "88200 of 88200 samples differ",
                        "noise32.wav": f"{n_wide} of {n_wide} samples differ",
                    },
                )
                and as_wanted(
                    lines_of(r_wi.stdout, "Damaged"),
                    {
                        "flipped.wav": "1 of 88200 samples differ, at 0:01.000",
                        **{f"{name}.wav": "although no sample differs" for name in headers},
                        "narrow.aiff": "its header gives another amount of audio than there is; ",
                        "single.aiff": "88200 samples of ",
                    },
                ),
                f"a copy made with --pcm-bits={bits} is compared as if the original were converted again",
                f"rc={r_wi.returncode}, {lines_of(r_wi.stdout, 'Changed')}, {lines_of(r_wi.stdout, 'Damaged')}",
            )
            r_wi = run("-e", "-x", "-p0", "-q", f"--pcm-bits={bits}", wi_src, wi_lib)
            check(
                r_wi.returncode == 1
                and parse_summary(r_wi.stdout)[:4] == (17, 7, 0, 10)
                and (wi_lib / "flipped.takx").read_bytes() == wi_copy
                and all((wi_lib / f"{name}.takx").read_bytes() == wi_copies[name] for name in headers)
                and all((wi_lib / f"{name}.takx").read_bytes() == copy for name, copy in aiff_copies.items()),
                f"with --pcm-bits={bits}, only the damaged originals keep their copies",
                f"rc={r_wi.returncode}, {parse_summary(r_wi.stdout)[:4]}, err={r_wi.stderr.strip()[-300:]!r}",
            )

        # Fields of a header that say nothing about the samples. Without them, the file cannot be converted again.
        fl_src = work / "fields"
        fl_src.mkdir()
        subformat = bytes([1, 0, 0, 0, 0, 0, 16, 0, 128, 0, 0, 170, 0, 56, 155, 113])
        write_wav_16s(fl_src / "align.wav", de_pcm)
        fmt = struct.pack("<HHIIHHHHI", 0xFFFE, 2, 44100, 44100 * 4, 4, 16, 22, 16, 3) + subformat
        data = b"WAVEfmt " + len(fmt).to_bytes(4, "little") + fmt + b"data" + len(de_pcm).to_bytes(4, "little") + de_pcm
        (fl_src / "guid.wav").write_bytes(b"RIFF" + len(data).to_bytes(4, "little") + data)
        # No audio at all, and a note behind it
        data = b"WAVEds64" + struct.pack("<IQQQI", 28, 0, 0, 0, 0) + b"fmt " + struct.pack("<I", 16) + fmt[:16]
        data = data.replace(fmt[:2], bytes([1, 0]), 1) + b"data" + bytes([255] * 4) + b"note" + struct.pack("<I", 10)
        (fl_src / "empty.wav").write_bytes(b"RF64" + bytes([255] * 4) + data + b"first take")
        fl_libs = {"takx": work / "fields_takx", "tak": work / "fields_tak"}
        assert run("-e", "-x", "-p0", "-q", fl_src, fl_libs["takx"]).returncode == 0
        assert run("-e", "-tak", "-p0", "-q", fl_src, fl_libs["tak"]).returncode == 1  # .tak holds no empty file
        edit_file(fl_src / "align.wav", 32, bytes([2, 0]))
        edit_file(fl_src / "guid.wav", 12 + 8 + 24 + 15, bytes([0]))
        edit_file(fl_src / "empty.wav", (fl_src / "empty.wav").stat().st_size - 10, b"other take")
        for kind, lib in fl_libs.items():
            r_fl = run("--verify", "--source", fl_src, lib)
            check(
                r_fl.returncode == 1
                and as_wanted(
                    lines_of(r_fl.stdout, "Changed"), {"empty.wav": "but not its audio"} if kind == "takx" else {}
                )
                and as_wanted(
                    lines_of(r_fl.stdout, "Damaged"),
                    {name: "its header is damaged, although no sample differs" for name in ("align.wav", "guid.wav")},
                ),
                f"a header that cannot be converted any more is damage, and an empty file has none (.{kind})",
                f"rc={r_fl.returncode}, {lines_of(r_fl.stdout, 'Changed')}, {lines_of(r_fl.stdout, 'Damaged')}",
            )

        # A length that the program did not know when it wrote the header, as a stream has it, and converted with -ihs.
        ih_src = work / "stream"
        ih_lib = work / "stream_lib"
        ih_src.mkdir()
        for name in ("tagged", "flipped"):
            write_wav_16s(ih_src / f"{name}.wav", de_pcm)
            data = (ih_src / f"{name}.wav").read_bytes()
            data = data[:12] + b"note\x0a\0\0\0first take" + data[12:40] + bytes(4) + data[44:]
            (ih_src / f"{name}.wav").write_bytes(data[:4] + (len(data) - 8).to_bytes(4, "little") + data[8:])
        assert run("-e", "-x", "-p0", "-q", "-ihs", ih_src, ih_lib).returncode == 0
        ih_copies = {name: (ih_lib / f"{name}.takx").read_bytes() for name in ("tagged", "flipped")}
        edit_file(ih_src / "tagged.wav", (ih_src / "tagged.wav").read_bytes().index(b"first take"), b"other take")
        whole = (ih_src / "flipped.wav").read_bytes()
        edit_file(ih_src / "flipped.wav", len(whole) // 2, bytes([whole[len(whole) // 2] ^ 0x40]))
        r_ih = run("--verify", "--source", ih_src, "-ihs", ih_lib)
        check(
            r_ih.returncode == 1
            and as_wanted(lines_of(r_ih.stdout, "Changed"), {"tagged.wav": "but not its audio"})
            and as_wanted(lines_of(r_ih.stdout, "Damaged"), {"flipped.wav": "1 of 88200 samples differ"}),
            "-ihs: the audio of a changed original goes on to the end of the file",
            f"rc={r_ih.returncode}, {lines_of(r_ih.stdout, 'Changed')}, {lines_of(r_ih.stdout, 'Damaged')}",
        )
        r_ih = run("--verify", "--source", ih_src, ih_lib)
        check(
            r_ih.returncode == 1
            and as_wanted(
                lines_of(r_ih.stdout, "Damaged"),
                {"tagged.wav": "Then give -ihs here, too", "flipped.wav": "Then give -ihs here, too"},
            ),
            "without it, the length in the header may be the damage, and the message names the option",
            f"rc={r_ih.returncode}, {lines_of(r_ih.stdout, 'Damaged')}",
        )
        r_ih = run("-e", "-x", "-p0", "-q", "-ihs", ih_src, ih_lib)
        check(
            r_ih.returncode == 1
            and parse_summary(r_ih.stdout)[:4] == (2, 1, 0, 1)
            and (ih_lib / "tagged.takx").read_bytes() != ih_copies["tagged"]
            and (ih_lib / "flipped.takx").read_bytes() == ih_copies["flipped"],
            "and a conversion with -ihs keeps the copy of the damaged original only",
            f"rc={r_ih.returncode}, {parse_summary(r_ih.stdout)[:4]}, err={r_ih.stderr.strip()[-300:]!r}",
        )

        # A .tak file does not tell that it is lossy. In a short sound between silence, what it lost is in one spot.
        lo_src = work / "lossy"
        lo_lib = work / "lossy_lib"
        lo_src.mkdir()
        burst = bytearray(len(de_pcm))
        rng = random.Random(79)
        for at in range(len(burst) // 2, len(burst) // 2 + 8000, 2):
            burst[at : at + 2] = rng.randrange(-9000, 9000).to_bytes(2, "little", signed=True)
        for name in ("tagged", "flipped"):
            write_wav_16s(lo_src / f"{name}.wav", bytes(burst))
            with_note(lo_src / f"{name}.wav", b"first take")

        def change_lossy_sources() -> None:
            for name in ("tagged", "flipped"):
                edit_file(lo_src / f"{name}.wav", (lo_src / f"{name}.wav").read_bytes().index(b"first take"), b"other take")
            edit_file(lo_src / "flipped.wav", 44 + len(burst) // 2 + 5, bytes([burst[len(burst) // 2 + 5] ^ 0x40]))

        assert run("-e", "-tak", "-p0", "-q", "-lossy0", lo_src, lo_lib).returncode == 0
        change_lossy_sources()
        r_lo = run("--verify", "--source", lo_src, lo_lib)
        hint = "made with -lossy? Then this is what it lost"
        check(
            as_wanted(lines_of(r_lo.stdout, "Damaged"), {"tagged.wav": hint, "flipped.wav": hint}),
            "a difference to a .tak that may be lossy is reported with that reason",
            f"rc={r_lo.returncode}, {lines_of(r_lo.stdout, 'Changed')}, {lines_of(r_lo.stdout, 'Damaged')}",
        )
        r_lo = run("-e", "-tak", "-p0", "-q", "-lossy0", lo_src, lo_lib)
        check(
            r_lo.returncode == 0 and parse_summary(r_lo.stdout)[1] == 2,
            "and with -lossy, both originals are converted again",
            f"rc={r_lo.returncode}, {parse_summary(r_lo.stdout)[:4]}, err={r_lo.stderr.strip()[-300:]!r}",
        )
        for name in ("tagged", "flipped"):
            write_wav_16s(lo_src / f"{name}.wav", bytes(burst))
            with_note(lo_src / f"{name}.wav", b"first take")
        assert run("-e", "-tak", "-p0", "-q", "-overwrite", lo_src, lo_lib).returncode == 0
        change_lossy_sources()
        r_lo = run("--verify", "--source", lo_src, lo_lib)
        check(
            as_wanted(lines_of(r_lo.stdout, "Changed"), {"tagged.wav": "but not its audio"})
            and as_wanted(lines_of(r_lo.stdout, "Damaged"), {"flipped.wav": "1 of 88200 samples differ"})
            and hint not in r_lo.stdout,
            "but not for a .tak that gives back the original",
            f"rc={r_lo.returncode}, {lines_of(r_lo.stdout, 'Changed')}, {lines_of(r_lo.stdout, 'Damaged')}",
        )

        # The format of a .wav may stand behind any number of other chunks.
        ch_src = work / "chunks"
        ch_lib = work / "chunks_lib"
        ch_src.mkdir()
        chunks = ch_src / "a.wav"
        write_wav_16s(chunks, de_pcm)
        data = chunks.read_bytes()
        data = data[:12] + b"JUNK\x02\0\0\0ab" * 300 + data[12:] + b"note\x0a\0\0\0first take"
        chunks.write_bytes(data[:4] + (len(data) - 8).to_bytes(4, "little") + data[8:])
        assert run("-e", "-x", "-p0", "-q", ch_src, ch_lib).returncode == 0
        edit_file(chunks, len(data) - 10, b"other take")
        r_ch = run("--verify", "--source", ch_src, ch_lib)
        check(
            r_ch.returncode == 0 and as_wanted(lines_of(r_ch.stdout, "Changed"), {"a.wav": "but not its audio"}),
            "new tags in a .wav with 300 chunks before its format are an edit",
            f"rc={r_ch.returncode}, out={r_ch.stdout[-300:]!r}",
        )
        r_ch = run("-e", "-x", "-p0", "-q", ch_src, ch_lib)
        check(
            r_ch.returncode == 0 and parse_summary(r_ch.stdout)[1] == 1,
            "and the file is converted again",
            f"rc={r_ch.returncode}, {parse_summary(r_ch.stdout)[:4]}, err={r_ch.stderr.strip()[-300:]!r}",
        )

    print(f"\nSUMMARY [folder_source_suite]: PASS={counts['passed']}, FAIL={counts['failed']}, TOTAL={counts['passed'] + counts['failed']}")
    return 0 if counts["failed"] == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
