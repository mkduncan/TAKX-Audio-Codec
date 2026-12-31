#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""End-to-end verification suite for recursive folder conversion and --verify in takc.

Works standalone against a packaged takc binary via `--takc <path>`, positional
`<path>`, or `TAKC_BIN`. Uses mutagen and/or metaflac when installed (required
when `--require-independent-reader` is passed).
"""
from __future__ import annotations

import argparse
import errno
import hashlib
import math
import os
import re
import select
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib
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


def make_minimal_png(width: int = 2, height: int = 2, seed: int = 0) -> bytes:
    """Create a valid minimal RGB PNG image."""

    def chunk(ctype: bytes, payload: bytes) -> bytes:
        crc = zlib.crc32(ctype + payload) & 0xFFFFFFFF
        return struct.pack(">I4s", len(payload), ctype) + payload + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    rows = bytearray()
    for y in range(height):
        rows.append(0)
        for x in range(width):
            rows.extend(((x * 110 + seed * 7) & 0xFF, (y * 90 + seed * 13) & 0xFF, (200 - seed * 3) & 0xFF))
    idat = zlib.compress(bytes(rows))
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")


def build_picture_block(
    pic_type: int, mime: str, desc: str, width: int, height: int, depth: int, colors: int, data: bytes
) -> bytes:
    mime_b = mime.encode("ascii")
    desc_b = desc.encode("utf-8")
    return (
        struct.pack(">II", pic_type, len(mime_b))
        + mime_b
        + struct.pack(">I", len(desc_b))
        + desc_b
        + struct.pack(">IIIII", width, height, depth, colors, len(data))
        + data
    )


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
    caff_hdr = struct.pack(">4sHH", b"caff", 1, 0)
    desc_payload = struct.pack(">d4sIIIII", float(sr), b"lpcm", 2, 4, 1, 2, 16)
    desc_chunk = struct.pack(">4sq", b"desc", len(desc_payload)) + desc_payload
    data_payload = struct.pack(">I", 0) + pcm_le
    data_chunk = struct.pack(">4sq", b"data", len(data_payload)) + data_payload
    path.write_bytes(caff_hdr + desc_chunk + data_chunk)


def write_au_16s(path: Path, pcm_le: bytes, sr: int = 44100) -> None:
    pcm_be = pcm16_le_to_be(pcm_le)
    hdr = struct.pack(">4sIIIII", b".snd", 24, len(pcm_be), 3, sr, 2)
    path.write_bytes(hdr + pcm_be)


def write_flac_16s_verbatim(
    path: Path,
    pcm_le: bytes,
    sr: int = 44100,
    tags: list[tuple[str, str]] | None = None,
    picture_blocks: list[bytes] | None = None,
) -> None:
    """Write a minimal RFC 9639 compliant FLAC using verbatim frames."""
    n_frames = len(pcm_le) // 4
    ch = 2
    bps = 16
    md5_digest = hashlib.md5(pcm_le).digest()

    block_size = min(1024, n_frames) if n_frames > 0 else 1024
    packed = (sr << 44) | ((ch - 1) << 41) | ((bps - 1) << 36) | n_frames
    streaminfo = (
        struct.pack(">HH", block_size, block_size)
        + b"\x00\x00\x00\x00\x00\x00"
        + packed.to_bytes(8, "big")
        + md5_digest
    )

    extra: list[tuple[int, bytes]] = []
    if tags:
        vendor = b"takx-folder-test"
        vc = bytearray(struct.pack("<I", len(vendor)) + vendor + struct.pack("<I", len(tags)))
        for k, v in tags:
            entry = f"{k}={v}".encode("utf-8")
            vc += struct.pack("<I", len(entry)) + entry
        extra.append((4, bytes(vc)))
    if picture_blocks:
        for pb in picture_blocks:
            extra.append((6, pb))

    out = bytearray(b"fLaC")
    out += bytes([0x00 if extra else 0x80]) + len(streaminfo).to_bytes(3, "big") + streaminfo
    for idx, (btype, payload) in enumerate(extra):
        is_last = 0x80 if (idx + 1 == len(extra)) else 0x00
        out += bytes([is_last | btype]) + len(payload).to_bytes(3, "big") + payload

    sr_code = {44100: 0b1001, 48000: 0b1010, 22050: 0b1000}.get(sr)
    if sr_code is None:
        raise ValueError(f"unsupported FLAC sample rate {sr}")

    pos = 0
    frame_no = 0
    while pos < n_frames:
        bs = min(block_size, n_frames - pos)
        hdr = bytearray(struct.pack(">HBB", 0xFFF8, (0b0111 << 4) | sr_code, ((ch - 1) << 4) | (0b100 << 1)))
        hdr.append(frame_no & 0x7F)
        hdr += struct.pack(">H", bs - 1)
        hdr.append(crc8_flac(hdr))

        samples = struct.unpack_from(f"<{bs * 2}h", pcm_le, pos * 4)
        ch_l = samples[0::2]
        ch_r = samples[1::2]
        frame = bytearray(hdr)
        frame.append(0x02)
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


def read_with_mutagen(path: Path) -> tuple[dict[str, list[str]], list[tuple]]:
    from mutagen.flac import FLAC

    af = FLAC(str(path))
    tags: dict[str, list[str]] = {}
    if af.tags:
        for k in af.tags.keys():
            tags[k.upper()] = list(af.tags[k])
    pics = [(p.type, p.mime, p.desc, p.width, p.height, p.depth, p.colors, bytes(p.data)) for p in af.pictures]
    return tags, pics


def read_with_metaflac(path: Path) -> tuple[dict[str, list[str]], list[bytes]]:
    r = subprocess.run(
        ["metaflac", "--export-tags-to=-", str(path)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if r.returncode != 0:
        raise RuntimeError(f"metaflac --export-tags-to=- failed: {r.stderr}")
    tags: dict[str, list[str]] = {}
    for line in r.stdout.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            tags.setdefault(k.upper(), []).append(v)
    rp = subprocess.run(["metaflac", "--export-picture-to=-", str(path)], capture_output=True)
    pics = [rp.stdout] if rp.returncode == 0 and rp.stdout else []
    return tags, pics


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


def parse_verify_summary(stdout_text: str) -> tuple[int, int, int, int, int]:
    m_files = re.search(r"Files:\s+(\d+)\s+total\s+\((\d+)\s+verified,\s+(\d+)\s+failed\)", stdout_text)
    m_bytes = re.search(r"Bytes:\s+(\d+)\s+verified", stdout_text)
    m_fail = re.search(r"Failures:\s+(\d+)", stdout_text)
    if not m_files or not m_bytes or not m_fail:
        raise AssertionError(f"Missing verify summary in stdout:\n{stdout_text}")
    return (
        int(m_files.group(1)),
        int(m_files.group(2)),
        int(m_files.group(3)),
        int(m_bytes.group(1)),
        int(m_fail.group(1)),
    )


def is_clean_3line_summary(stdout_text: str, left_out: int = 0) -> bool:
    """Three lines, and a fourth when files were left out."""
    if "\r" in stdout_text or "[OK]" in stdout_text:
        return False
    lines = stdout_text.strip().splitlines()
    return (
        len(lines) == (4 if left_out else 3)
        and lines[3:] == ([f"Left out: {left_out}"] if left_out else [])
        and lines[0].startswith("Files: ")
        and lines[1].startswith("Bytes: ")
        and lines[2].startswith("Failures: ")
    )


def run_takc(takc: str, args: list[str]) -> subprocess.CompletedProcess:
    return subprocess.run([takc, *args], capture_output=True, text=True, encoding="utf-8", errors="replace")


def run_with_pty(cmd: list[str], tag_token: str, timeout_s: float = 60.0) -> tuple[int, str, list[float]]:
    """Run cmd with stdout attached to a real POSIX PTY and record progress timestamps."""
    import pty

    master_fd, slave_fd = pty.openpty()
    t_start = time.monotonic()
    proc = subprocess.Popen(cmd, stdout=slave_fd, stderr=subprocess.PIPE, close_fds=True)
    os.close(slave_fd)

    buf = bytearray()
    progress_times: list[float] = []
    deadline = t_start + timeout_s
    try:
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                proc.kill()
                raise TimeoutError(f"PTY command timed out after {timeout_s}s: {cmd}")
            rlist, _, _ = select.select([master_fd], [], [], min(0.2, remaining))
            if rlist:
                try:
                    chunk = os.read(master_fd, 4096)
                except OSError as exc:
                    if exc.errno == errno.EIO:
                        break
                    raise
                if not chunk:
                    break
                now = time.monotonic()
                buf.extend(chunk)
                text_chunk = chunk.decode("utf-8", errors="replace")
                if "\r" in text_chunk or tag_token in text_chunk or "%" in text_chunk:
                    progress_times.append(now)
            elif proc.poll() is not None:
                # Drain any trailing buffered bytes before exiting.
                try:
                    chunk = os.read(master_fd, 4096)
                    if chunk:
                        buf.extend(chunk)
                        continue
                except OSError as exc:
                    if exc.errno != errno.EIO:
                        raise
                break
    finally:
        os.close(master_fd)

    rc = proc.wait(timeout=10.0)
    t_end = time.monotonic()
    if progress_times:
        # Include start and end boundaries to detect any >1s stall at start or tail.
        all_times = [t_start, *progress_times, t_end]
    else:
        all_times = [t_start, t_end]
    return rc, buf.decode("utf-8", errors="replace"), all_times


def strip_ansi_conpty(text: str) -> str:
    """Convert ConPTY cursor-position sequences to newlines and strip OSC/CSI ANSI escapes."""
    text = re.sub(r"\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)", "", text)
    text = re.sub(r"\x1b\[\d+;\d+H", "\n", text)
    text = re.sub(r"\x1b\[[0-?]*[ -/]*[@-~]", "", text)
    return text


def run_with_conpty(cmd: list[str], tag_token: str, timeout_s: float = 60.0) -> tuple[int, str, list[float]]:
    """Run cmd inside a Windows ConPTY pseudo console and record progress timestamps."""
    import ctypes
    from ctypes import wintypes

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

    HANDLE = ctypes.c_void_p
    SIZE_T = ctypes.c_size_t
    DWORD = wintypes.DWORD
    BOOL = wintypes.BOOL
    LPVOID = ctypes.c_void_p
    LPCWSTR = wintypes.LPCWSTR
    LPWSTR = wintypes.LPWSTR

    class COORD(ctypes.Structure):
        _fields_ = [("X", ctypes.c_short), ("Y", ctypes.c_short)]

    class STARTUPINFOW(ctypes.Structure):
        _fields_ = [
            ("cb", DWORD),
            ("lpReserved", LPWSTR),
            ("lpDesktop", LPWSTR),
            ("lpTitle", LPWSTR),
            ("dwX", DWORD),
            ("dwY", DWORD),
            ("dwXSize", DWORD),
            ("dwYSize", DWORD),
            ("dwXCountChars", DWORD),
            ("dwYCountChars", DWORD),
            ("dwFillAttribute", DWORD),
            ("dwFlags", DWORD),
            ("wShowWindow", wintypes.WORD),
            ("cbReserved2", wintypes.WORD),
            ("lpReserved2", ctypes.POINTER(ctypes.c_byte)),
            ("hStdInput", HANDLE),
            ("hStdOutput", HANDLE),
            ("hStdError", HANDLE),
        ]

    class STARTUPINFOEXW(ctypes.Structure):
        _fields_ = [("StartupInfo", STARTUPINFOW), ("lpAttributeList", LPVOID)]

    class PROCESS_INFORMATION(ctypes.Structure):
        _fields_ = [
            ("hProcess", HANDLE),
            ("hThread", HANDLE),
            ("dwProcessId", DWORD),
            ("dwThreadId", DWORD),
        ]

    kernel32.CreatePipe.argtypes = [ctypes.POINTER(HANDLE), ctypes.POINTER(HANDLE), LPVOID, DWORD]
    kernel32.CreatePipe.restype = BOOL
    kernel32.CloseHandle.argtypes = [HANDLE]
    kernel32.CloseHandle.restype = BOOL
    kernel32.CreatePseudoConsole.argtypes = [COORD, HANDLE, HANDLE, DWORD, ctypes.POINTER(HANDLE)]
    kernel32.CreatePseudoConsole.restype = ctypes.c_long
    kernel32.ClosePseudoConsole.argtypes = [HANDLE]
    kernel32.ClosePseudoConsole.restype = None
    kernel32.InitializeProcThreadAttributeList.argtypes = [LPVOID, DWORD, DWORD, ctypes.POINTER(SIZE_T)]
    kernel32.InitializeProcThreadAttributeList.restype = BOOL
    kernel32.UpdateProcThreadAttribute.argtypes = [
        LPVOID, DWORD, SIZE_T, LPVOID, SIZE_T, LPVOID, ctypes.POINTER(SIZE_T)
    ]
    kernel32.UpdateProcThreadAttribute.restype = BOOL
    kernel32.DeleteProcThreadAttributeList.argtypes = [LPVOID]
    kernel32.DeleteProcThreadAttributeList.restype = None
    kernel32.CreateProcessW.argtypes = [
        LPCWSTR, LPWSTR, LPVOID, LPVOID, BOOL, DWORD, LPVOID, LPCWSTR, LPVOID, ctypes.POINTER(PROCESS_INFORMATION)
    ]
    kernel32.CreateProcessW.restype = BOOL
    kernel32.ReadFile.argtypes = [HANDLE, LPVOID, DWORD, ctypes.POINTER(DWORD), LPVOID]
    kernel32.ReadFile.restype = BOOL
    kernel32.WaitForSingleObject.argtypes = [HANDLE, DWORD]
    kernel32.WaitForSingleObject.restype = DWORD
    kernel32.GetExitCodeProcess.argtypes = [HANDLE, ctypes.POINTER(DWORD)]
    kernel32.GetExitCodeProcess.restype = BOOL
    kernel32.TerminateProcess.argtypes = [HANDLE, wintypes.UINT]
    kernel32.TerminateProcess.restype = BOOL

    PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE = 0x00020016
    EXTENDED_STARTUPINFO_PRESENT = 0x00080000
    STARTF_USESTDHANDLES = 0x00000100
    WAIT_OBJECT_0 = 0x00000000

    h_in_r, h_in_w = HANDLE(), HANDLE()
    h_out_r, h_out_w = HANDLE(), HANDLE()
    if not kernel32.CreatePipe(ctypes.byref(h_in_r), ctypes.byref(h_in_w), None, 0):
        raise OSError(ctypes.get_last_error(), "CreatePipe(in) failed")
    if not kernel32.CreatePipe(ctypes.byref(h_out_r), ctypes.byref(h_out_w), None, 0):
        kernel32.CloseHandle(h_in_r)
        kernel32.CloseHandle(h_in_w)
        raise OSError(ctypes.get_last_error(), "CreatePipe(out) failed")

    hpc = HANDLE()
    hr = kernel32.CreatePseudoConsole(COORD(120, 30), h_in_r, h_out_w, 0, ctypes.byref(hpc))
    kernel32.CloseHandle(h_in_r)
    kernel32.CloseHandle(h_out_w)
    if hr != 0:
        kernel32.CloseHandle(h_in_w)
        kernel32.CloseHandle(h_out_r)
        raise OSError(hr, f"CreatePseudoConsole failed: 0x{hr & 0xFFFFFFFF:08X}")

    attr_size = SIZE_T(0)
    kernel32.InitializeProcThreadAttributeList(None, 1, 0, ctypes.byref(attr_size))
    attr_buf = ctypes.create_string_buffer(attr_size.value)
    attr_list = ctypes.cast(attr_buf, LPVOID)
    if not kernel32.InitializeProcThreadAttributeList(attr_list, 1, 0, ctypes.byref(attr_size)):
        kernel32.ClosePseudoConsole(hpc)
        kernel32.CloseHandle(h_in_w)
        kernel32.CloseHandle(h_out_r)
        raise OSError(ctypes.get_last_error(), "InitializeProcThreadAttributeList failed")

    attr_initialized = True
    hpc_closed = False
    pi = PROCESS_INFORMATION()
    buf = bytearray()
    progress_times: list[float] = []
    reader_err: list[BaseException] = []
    t_start = time.monotonic()

    def reader() -> None:
        raw = ctypes.create_string_buffer(4096)
        n_read = DWORD(0)
        try:
            while True:
                ok = kernel32.ReadFile(h_out_r, raw, 4096, ctypes.byref(n_read), None)
                if not ok or n_read.value == 0:
                    break
                chunk = raw.raw[: n_read.value]
                now = time.monotonic()
                buf.extend(chunk)
                text_chunk = chunk.decode("utf-8", errors="replace")
                if "\r" in text_chunk or tag_token in text_chunk or "%" in text_chunk:
                    progress_times.append(now)
        except BaseException as exc:
            reader_err.append(exc)

    reader_thread = threading.Thread(target=reader, daemon=True)
    try:
        # Pass the pseudo console handle value directly as LPVOID (not byref).
        if not kernel32.UpdateProcThreadAttribute(
            attr_list,
            0,
            SIZE_T(PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE),
            LPVOID(hpc.value),
            SIZE_T(ctypes.sizeof(HANDLE)),
            None,
            None,
        ):
            raise OSError(ctypes.get_last_error(), "UpdateProcThreadAttribute failed")

        si = STARTUPINFOEXW()
        si.StartupInfo.cb = ctypes.sizeof(STARTUPINFOEXW)
        # Force std handles to bind to ConPTY even when parent stdout/stderr are redirected pipes.
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES
        si.StartupInfo.hStdInput = None
        si.StartupInfo.hStdOutput = None
        si.StartupInfo.hStdError = None
        si.lpAttributeList = attr_list
        cmdline = ctypes.create_unicode_buffer(subprocess.list2cmdline(cmd))

        t_start = time.monotonic()
        if not kernel32.CreateProcessW(
            None,
            cmdline,
            None,
            None,
            False,
            EXTENDED_STARTUPINFO_PRESENT,
            None,
            None,
            ctypes.byref(si),
            ctypes.byref(pi),
        ):
            raise OSError(ctypes.get_last_error(), f"CreateProcessW failed: {cmd}")

        reader_thread.start()
        wait_ms = int(max(1, timeout_s * 1000.0))
        wres = kernel32.WaitForSingleObject(pi.hProcess, wait_ms)
        if wres != WAIT_OBJECT_0:
            kernel32.TerminateProcess(pi.hProcess, 1)
            kernel32.WaitForSingleObject(pi.hProcess, 5000)
            raise TimeoutError(f"ConPTY command timed out after {timeout_s}s: {cmd}")

        exit_code = DWORD(0)
        kernel32.GetExitCodeProcess(pi.hProcess, ctypes.byref(exit_code))
        rc = int(exit_code.value)

        # Close pseudo console so the reader thread sees EOF on h_out_r cleanly.
        kernel32.ClosePseudoConsole(hpc)
        hpc_closed = True
        reader_thread.join(timeout=5.0)
        if reader_err:
            raise reader_err[0]
    finally:
        if pi.hThread:
            kernel32.CloseHandle(pi.hThread)
        if pi.hProcess:
            kernel32.CloseHandle(pi.hProcess)
        if attr_initialized:
            kernel32.DeleteProcThreadAttributeList(attr_list)
        if not hpc_closed:
            kernel32.ClosePseudoConsole(hpc)
        kernel32.CloseHandle(h_in_w)
        kernel32.CloseHandle(h_out_r)

    t_end = time.monotonic()
    if progress_times:
        all_times = [t_start, *progress_times, t_end]
    else:
        all_times = [t_start, t_end]
    return rc, strip_ansi_conpty(buf.decode("utf-8", errors="replace")), all_times


def max_gap(timestamps: list[float]) -> float:
    if len(timestamps) < 2:
        return 0.0
    return max(b - a for a, b in zip(timestamps, timestamps[1:]))


def main() -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    parser = argparse.ArgumentParser()
    parser.add_argument("takc_pos", nargs="?", default=None)
    parser.add_argument("--takc", dest="takc_opt", default=None)
    parser.add_argument("--require-independent-reader", action="store_true")
    ns = parser.parse_args()
    takc = resolve_takc(ns.takc_opt or ns.takc_pos)

    if not os.path.exists(takc):
        print(f"[FAIL] takc binary not found: {takc}")
        return 1

    has_mutagen = False
    try:
        import mutagen.flac  # noqa: F401

        has_mutagen = True
    except ImportError:
        has_mutagen = False
    has_metaflac = shutil.which("metaflac") is not None

    if ns.require_independent_reader and not (has_mutagen or has_metaflac):
        print("[FAIL] --require-independent-reader set, but neither mutagen nor metaflac is available")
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
        flac_meta_expected: dict[Path, tuple[Path, list[tuple[str, str]], dict[str, list[str]], list[tuple], bytes]] = {}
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
                tags_list = [
                    ("ARTIST", f"Artist_{stem_prefix}_{idx:03d}"),
                    ("ARTIST", f"Guest_{idx:03d}"),
                    ("GENRE", "Jazz"),
                    ("GENRE", "Live"),
                    ("TITLE", f"Track_{idx:03d}"),
                    ("ALBUM", f"アルバム_{idx % 5}"),
                ]
                png = make_minimal_png(2, 2, seed=idx % 17)
                desc = f"Front Cover — {stem_prefix}_{idx:03d}"
                pic_block = build_picture_block(3, "image/png", desc, 2, 2, 24, 0, png)
                writer(full_src, pcm, tags=tags_list, picture_blocks=[pic_block])
                exp_tags_map: dict[str, list[str]] = {}
                for k, v in tags_list:
                    exp_tags_map.setdefault(k.upper(), []).append(v)
                exp_pics = [(3, "image/png", desc, 2, 2, 24, 0, png)]
                flac_meta_expected[rel_out] = (full_src, tags_list, exp_tags_map, exp_pics, png)
            else:
                writer(full_src, pcm)

        (src_root / "cover.txt").write_text("not audio", encoding="utf-8")

        print(f"=== 1. Convert {total_generated} files across 5 formats & Unicode nested folders ===")
        r1 = run_takc(takc, ["-e", "-x", "-p2", str(src_root), str(out_root)])
        check(r1.returncode == 0, "initial 200-file folder convert exits 0", r1.stderr.strip()[:200])
        check(
            is_clean_3line_summary(r1.stdout, left_out=1),
            "non-TTY convert stdout contains only 3-line summary and that cover.txt was left out",
            repr(r1.stdout[:200]),
        )
        tot, conv, skip, fail_cnt, b_before, b_after = parse_summary(r1.stdout)
        check(
            (tot, conv, skip, fail_cnt) == (200, 200, 0, 0),
            "initial summary counts match 200/200/0/0",
            f"got {tot}/{conv}/{skip}/{fail_cnt}",
        )
        check(
            b_before > 0 and b_after > 0 and b_after < b_before,
            "bytes summary positive & compressed",
            f"{b_before} -> {b_after}",
        )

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
            if rel_out in flac_meta_expected:
                rfi = run_takc(takc, ["-fi", str(full_out)])
                _, tags_list, _, _, _ = flac_meta_expected[rel_out]
                for k, v in tags_list:
                    if f"{k} = {v}" not in rfi.stdout:
                        tag_mismatches += 1
                if "METADATA_BLOCK_PICTURE = <embedded picture:" not in rfi.stdout:
                    tag_mismatches += 1
        check(mismatches == 0, f"all {len(expected_hashes)} decoded PCM SHA-256 hashes match", f"mismatches={mismatches}")
        check(
            tag_mismatches == 0,
            f"all {len(flac_meta_expected)} FLAC multi-valued tags & cover-art summaries preserved in .takx",
            f"mismatches={tag_mismatches}",
        )

        # Decode 5 FLAC-sourced .takx files (one per Unicode subfolder) back to .flac and verify via mutagen/metaflac.
        sample_flacs: list[Path] = []
        seen_parents: set[Path] = set()
        for rel_out in sorted(flac_meta_expected.keys()):
            if rel_out.parent not in seen_parents:
                seen_parents.add(rel_out.parent)
                sample_flacs.append(rel_out)
        check(len(sample_flacs) == 5, "selected 5 FLAC samples across all Unicode subfolders", f"got {len(sample_flacs)}")
        if has_mutagen or has_metaflac:
            rt_flac_ok = True
            rt_detail = ""
            for idx_s, rel_out in enumerate(sample_flacs):
                _, _, exp_tags_map, exp_pics, exp_png = flac_meta_expected[rel_out]
                out_flac = tmp / f"rt_sample_{idx_s}.flac"
                rd_fl = run_takc(takc, ["-d", "-overwrite", "-q", str(out_root / rel_out), str(out_flac)])
                if rd_fl.returncode != 0 or not out_flac.is_file():
                    rt_flac_ok = False
                    rt_detail = f"decode failed for {rel_out}: {rd_fl.stderr.strip()[:120]}"
                    break
                if has_mutagen:
                    got_tags, got_pics = read_with_mutagen(out_flac)
                    if got_tags != exp_tags_map or got_pics != exp_pics:
                        rt_flac_ok = False
                        rt_detail = f"mutagen mismatch for {rel_out}: tags={got_tags} pics={len(got_pics)}"
                        break
                if has_metaflac:
                    mf_tags, mf_pics = read_with_metaflac(out_flac)
                    if mf_tags != exp_tags_map or len(mf_pics) != 1 or mf_pics[0] != exp_png:
                        rt_flac_ok = False
                        rt_detail = f"metaflac mismatch for {rel_out}"
                        break
            check(rt_flac_ok, "independent reader confirms tags & cover picture bytes survive FLAC -> TAK-X -> FLAC", rt_detail)
        else:
            print("  [SKIP] neither mutagen nor metaflac installed for decoded FLAC check")

        print("\n=== 2. Incremental rerun skips up-to-date files ===")
        r2 = run_takc(takc, ["-e", "-x", "-p2", str(src_root), str(out_root)])
        check(r2.returncode == 0, "second run exits 0")
        check(
            is_clean_3line_summary(r2.stdout, left_out=1),
            "non-TTY second run stdout contains only 3-line summary and that cover.txt was left out",
            repr(r2.stdout[:200]),
        )
        tot2, conv2, skip2, fail2, _, _ = parse_summary(r2.stdout)
        check(
            (tot2, conv2, skip2, fail2) == (200, 0, 200, 0),
            "second run converts 0 and skips 200",
            f"got {tot2}/{conv2}/{skip2}/{fail2}",
        )

        print("\n=== 3. takc --verify on clean and damaged 200-file folders ===")
        rv_ok = run_takc(takc, ["--verify", str(out_root)])
        check(rv_ok.returncode == 0, "--verify on clean 200-file folder exits 0", rv_ok.stderr.strip()[:200])
        check(
            is_clean_3line_summary(rv_ok.stdout),
            "non-TTY --verify stdout contains only 3-line summary",
            repr(rv_ok.stdout[:200]),
        )
        v_tot, v_ok, v_fail, v_bytes, v_fail2 = parse_verify_summary(rv_ok.stdout)
        check(
            (v_tot, v_ok, v_fail, v_fail2) == (200, 200, 0, 0) and v_bytes > 0,
            "--verify clean summary matches 200/200/0",
            f"got {v_tot}/{v_ok}/{v_fail} bytes={v_bytes}",
        )

        out_damaged = tmp / "encoded_damaged"
        shutil.copytree(out_root, out_damaged)
        dmg_target = out_damaged / subdirs[2] / "Песня_002.takx"
        dmg_bytes = bytearray(dmg_target.read_bytes())
        dmg_bytes[len(dmg_bytes) // 2] ^= 0x55
        dmg_target.write_bytes(bytes(dmg_bytes))

        rv_dmg = run_takc(takc, ["--verify", str(out_damaged)])
        check(rv_dmg.returncode == 1, "--verify with 1 damaged file exits 1", f"got {rv_dmg.returncode}")
        check(
            is_clean_3line_summary(rv_dmg.stdout),
            "non-TTY damaged --verify stdout contains only 3-line summary",
            repr(rv_dmg.stdout[:200]),
        )
        d_tot, d_ok, d_fail, _, d_fail2 = parse_verify_summary(rv_dmg.stdout)
        check(
            (d_tot, d_ok, d_fail, d_fail2) == (200, 199, 1, 1),
            "--verify damaged summary matches 200/199/1",
            f"got {d_tot}/{d_ok}/{d_fail}",
        )
        check(
            "Песня_002.takx" in rv_dmg.stderr,
            "--verify names the damaged file on stderr",
            rv_dmg.stderr.strip()[:200],
        )

        print("\n=== 4. Modify 1 file + add 1 new file -> converts exactly 2 ===")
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
        check(
            (tot3, conv3, skip3, fail3) == (201, 2, 199, 0),
            "incremental update converts 2, skips 199",
            f"got {tot3}/{conv3}/{skip3}/{fail3}",
        )
        rd_mod = run_takc(takc, ["-d", "-overwrite", "-q", str(out_root / subdirs[0] / "曲_000.takx"), str(decode_tmp)])
        check(
            rd_mod.returncode == 0
            and hashlib.sha256(read_wav_pcm(decode_tmp)).hexdigest() == hashlib.sha256(mod_pcm).hexdigest(),
            "modified file re-encoded with updated PCM",
        )

        # 4b: Restoring an older file (earlier mtime than existing .takx) must trigger re-conversion.
        old_pcm = make_pcm16_stereo(2560, 7777)
        write_wav_16s(mod_src, old_pcm)
        older_t = time.time() - 86400.0
        os.utime(mod_src, (older_t, older_t))
        r3b = run_takc(takc, ["-e", "-x", "-p2", "-q", str(src_root), str(out_root)])
        check(r3b.returncode == 0, "restored older-mtime update exits 0")
        tot3b, conv3b, skip3b, fail3b, _, _ = parse_summary(r3b.stdout)
        check(
            (tot3b, conv3b, skip3b, fail3b) == (201, 1, 200, 0),
            "restored older-mtime file triggers re-conversion (1/200)",
            f"got {tot3b}/{conv3b}/{skip3b}/{fail3b}",
        )
        rd_old = run_takc(takc, ["-d", "-overwrite", "-q", str(out_root / subdirs[0] / "曲_000.takx"), str(decode_tmp)])
        check(
            rd_old.returncode == 0
            and hashlib.sha256(read_wav_pcm(decode_tmp)).hexdigest() == hashlib.sha256(old_pcm).hexdigest(),
            "restored older-mtime file re-encoded with restored PCM",
        )

        # 4c: Changing file size while keeping identical mtime must trigger re-conversion.
        st_before = os.stat(mod_src)
        sz_pcm = make_pcm16_stereo(3072, 6666)
        write_wav_16s(mod_src, sz_pcm)
        os.utime(mod_src, ns=(st_before.st_atime_ns, st_before.st_mtime_ns))
        r3c = run_takc(takc, ["-e", "-x", "-p2", "-q", str(src_root), str(out_root)])
        check(r3c.returncode == 0, "size-changed same-mtime update exits 0")
        tot3c, conv3c, skip3c, fail3c, _, _ = parse_summary(r3c.stdout)
        check(
            (tot3c, conv3c, skip3c, fail3c) == (201, 1, 200, 0),
            "size-changed same-mtime file triggers re-conversion (1/200)",
            f"got {tot3c}/{conv3c}/{skip3c}/{fail3c}",
        )
        rd_sz = run_takc(takc, ["-d", "-overwrite", "-q", str(out_root / subdirs[0] / "曲_000.takx"), str(decode_tmp)])
        check(
            rd_sz.returncode == 0
            and hashlib.sha256(read_wav_pcm(decode_tmp)).hexdigest() == hashlib.sha256(sz_pcm).hexdigest(),
            "size-changed same-mtime file re-encoded with updated PCM",
        )
        r3d = run_takc(takc, ["-e", "-x", "-p2", "-q", str(src_root), str(out_root)])
        tot3d, conv3d, skip3d, fail3d, _, _ = parse_summary(r3d.stdout)
        check(
            r3d.returncode == 0 and (tot3d, conv3d, skip3d, fail3d) == (201, 0, 201, 0),
            "unchanged rerun after 4c converts 0 and skips 201",
            f"got {tot3d}/{conv3d}/{skip3d}/{fail3d}",
        )

        print("\n=== 5. Planted corrupt input is reported while rest finish ===")
        corrupt_rel = subdirs[2] / "Песня_corrupt.flac"
        corrupt_src = src_root / corrupt_rel
        corrupt_src.write_bytes(b"fLaC\x80\x00\x00\x05corrupt_payload")
        out_corrupt_test = tmp / "encoded_with_corrupt"
        r4 = run_takc(takc, ["-e", "-x", "-p2", "-q", str(src_root), str(out_corrupt_test)])
        check(r4.returncode == 1, "corrupt input causes exit code 1", f"got {r4.returncode}")
        tot4, conv4, skip4, fail4, _, _ = parse_summary(r4.stdout)
        check(
            (tot4, conv4, skip4, fail4) == (202, 201, 0, 1),
            "corrupt run converts 201 and reports 1 failure",
            f"got {tot4}/{conv4}/{skip4}/{fail4}",
        )
        check("Песня_corrupt.flac" in r4.stderr, "corrupt filename reported on stderr")
        check(not (out_corrupt_test / corrupt_rel.with_suffix(".takx")).exists(), "no final .takx written for corrupt input")

        print("\n=== 6. Interrupted run leaves no partial file under a final name ===")
        intr_src = tmp / "intr_src"
        intr_out = tmp / "intr_out"
        intr_src.mkdir()
        for i in range(16):
            p = intr_src / f"long_{i:02d}.wav"
            write_wav_16s(p, make_pcm16_stereo(88200, 500 + i))

        creationflags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
        proc = subprocess.Popen(
            [takc, "-e", "-x", "-p4m", "-tn1", "-q", str(intr_src), str(intr_out)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            creationflags=creationflags,
        )
        deadline = time.time() + 45.0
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
            time.sleep(0.01)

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
            interrupted_alive and len(final_files) >= 1 and len(final_files) < 16 and saw_temp,
            "run was interrupted mid-conversion after finalizing >=1 file",
            f"alive={interrupted_alive}, final={len(final_files)}, saw_temp={saw_temp}",
        )
        check(
            len(bad_partials) == 0,
            "interrupted run left 0 invalid files under final .takx names",
            f"checked={len(final_files)}, bad={bad_partials}",
        )

        r5 = run_takc(takc, ["-e", "-x", "-p0", "-q", str(intr_src), str(intr_out)])
        check(r5.returncode == 0, "post-interrupt rerun exits 0")
        tot5, conv5, skip5, fail5, _, _ = parse_summary(r5.stdout)
        check(
            tot5 == 16 and (conv5 + skip5) == 16 and fail5 == 0,
            "post-interrupt rerun reaches 16/16 valid outputs",
            f"got {tot5}/{conv5}/{skip5}/{fail5}",
        )

        print("\n=== 7. Real TTY progress check (>= 1/s on terminal) ===")
        pty_runner = run_with_pty if os.name == "posix" else run_with_conpty
        tty_src = tmp / "tty_src"
        tty_out = tmp / "tty_out"
        tty_src.mkdir()
        for i in range(8):
            write_wav_16s(tty_src / f"tty_{i:02d}.wav", make_pcm16_stereo(88200, 900 + i))
        p_rc, p_out, p_times = pty_runner(
            [takc, "-e", "-x", "-p4m", "-tn1", str(tty_src), str(tty_out)],
            tag_token="[encode",
            timeout_s=90.0,
        )
        enc_gap = max_gap(p_times)
        enc_updates = max(0, len(p_times) - 2)
        check(
            p_rc == 0 and "[encode" in p_out and enc_updates >= 2 and enc_gap <= 1.0,
            "TTY folder encode emits progress >= 1/s",
            f"rc={p_rc}, updates={enc_updates}, max_gap={enc_gap:.3f}s",
        )
        ptot, pconv, pskip, pfail, _, _ = parse_summary(p_out)
        check(
            (ptot, pconv, pskip, pfail) == (8, 8, 0, 0),
            "TTY folder encode prints final summary 8/8/0/0",
            f"got {ptot}/{pconv}/{pskip}/{pfail}",
        )

        # 24 minutes of audio, so that verifying it outlasts the terminal's redraw interval on a fast machine too.
        ver_src = tmp / "tty_verify.wav"
        ver_dir = tmp / "tty_verify"
        ver_dir.mkdir()
        write_wav_16s(ver_src, make_pcm16_stereo(88200, 950) * 60)
        r_ver = run_takc(takc, ["-e", "-x", "-p0", "-q", str(ver_src), str(ver_dir / "v_00.takx")])
        check(r_ver.returncode == 0, "long file for the TTY --verify check encodes")
        for i in range(1, 12):
            shutil.copyfile(ver_dir / "v_00.takx", ver_dir / f"v_{i:02d}.takx")
        v_rc, v_out, v_times = pty_runner(
            [takc, "--verify", str(ver_dir)],
            tag_token="[verify",
            timeout_s=60.0,
        )
        ver_gap = max_gap(v_times)
        ver_updates = max(0, len(v_times) - 2)
        check(
            v_rc == 0 and "[verify" in v_out and ver_updates >= 1 and ver_gap <= 1.0,
            "TTY --verify emits progress >= 1/s",
            f"rc={v_rc}, updates={ver_updates}, max_gap={ver_gap:.3f}s",
        )
        vt, vo, vf, _, vf2 = parse_verify_summary(v_out)
        check(
            (vt, vo, vf, vf2) == (12, 12, 0, 0),
            "TTY --verify prints final summary 12/12/0",
            f"got {vt}/{vo}/{vf}",
        )

        print("\n=== 8. Nested output directory skip & collision detection ===")
        nested_src = tmp / "nested_src"
        nested_out = nested_src / "takx_out"
        nested_src.mkdir()
        nested_out.mkdir()
        write_wav_16s(nested_src / "a.wav", make_pcm16_stereo(1024, 1))
        write_wav_16s(nested_out / "ignore_me.wav", make_pcm16_stereo(1024, 9))
        r6 = run_takc(takc, ["-e", "-x", "-p0", "-q", str(nested_src), str(nested_out)])
        tot6, conv6, skip6, fail6, _, _ = parse_summary(r6.stdout)
        check(
            r6.returncode == 0 and (tot6, conv6, skip6, fail6) == (1, 1, 0, 0),
            "nested output dir is skipped cleanly",
            f"got {tot6}/{conv6}/{skip6}/{fail6}",
        )

        col_src = tmp / "col_src"
        col_out = tmp / "col_out"
        col_src.mkdir()
        write_wav_16s(col_src / "same.wav", make_pcm16_stereo(1024, 2))
        write_aiff_16s(col_src / "same.aiff", make_pcm16_stereo(1024, 3))
        r7 = run_takc(takc, ["-e", "-x", "-p0", "-q", str(col_src), str(col_out)])
        tot7, conv7, skip7, fail7, _, _ = parse_summary(r7.stdout)
        check(
            r7.returncode == 1 and (tot7, conv7, skip7, fail7) == (2, 0, 0, 2),
            "destination collision fails both entries without silent clobber",
            f"got {tot7}/{conv7}/{skip7}/{fail7}",
        )

        # Two names that only the file system treats as one: the first output stays, also with -overwrite.
        case_src = tmp / "case_src"
        case_out = tmp / "case_out"
        case_src.mkdir()
        first_pcm = make_pcm16_stereo(1024, 4)
        write_aiff_16s(case_src / "\u00c4rger.aiff", first_pcm)
        write_wav_16s(case_src / "\u00e4rger.wav", make_pcm16_stereo(1024, 5))
        same_name = (case_src / "\u00c4RGER.aiff").exists()
        for label, extra, expected in (
            ("first run", [], (2, 1, 0, 1)),
            ("second run", [], (2, 0, 1, 1)),
            ("-overwrite", ["-overwrite"], (2, 1, 0, 1)),
        ):
            rc = run_takc(takc, ["-e", "-x", "-p0", "-q", *extra, str(case_src), str(case_out)])
            got = parse_summary(rc.stdout)[:4]
            if not same_name:
                expected = (2, 0, 2, 0) if label == "second run" else (2, 2, 0, 0)
            case_wav = tmp / "case.wav"
            run_takc(takc, ["-d", "-overwrite", "-q", str(case_out / "\u00c4rger.takx"), str(case_wav)])
            check(
                got == expected
                and rc.returncode == int(same_name)
                and ("collision" in rc.stderr) == same_name
                and read_wav_pcm(case_wav) == first_pcm,
                f"names that differ only in case keep the first output ({label}, one name: {same_name})",
                f"got {got}, rc={rc.returncode}, stderr={rc.stderr!r}",
            )

        print("\n=== 9. Oversized (> 12 MiB) FLAC picture emits one warning ===")
        big_src = tmp / "big_pic_src"
        big_out = tmp / "big_pic_out"
        big_src.mkdir()
        big_flac = big_src / "oversized_cover.flac"
        big_pcm = make_pcm16_stereo(2048, 31415)
        small_png = make_minimal_png(2, 2, seed=5)
        small_pic_block = build_picture_block(3, "image/png", "Small Front", 2, 2, 24, 0, small_png)
        big_payload = b"\x00" * (12 * 1024 * 1024 + 1024)
        big_pic_block = build_picture_block(6, "image/png", "Huge Back", 4, 4, 24, 0, big_payload)
        big_tags = [("ARTIST", "BigPicArtist"), ("TITLE", "BigPicTrack")]
        write_flac_16s_verbatim(big_flac, big_pcm, tags=big_tags, picture_blocks=[big_pic_block, small_pic_block])

        single_out = tmp / "oversized_single.takx"
        rs = run_takc(takc, ["-e", "-x", "-p0", "-q", "-overwrite", str(big_flac), str(single_out)])
        rs_warns = [ln for ln in rs.stderr.splitlines() if "Warning:" in ln and "picture" in ln]
        check(
            rs.returncode == 0
            and len(rs_warns) == 1
            and "oversized_cover.flac" in rs_warns[0]
            and str(len(big_pic_block)) in rs_warns[0],
            "single-file encode emits 1 warning naming file and oversized picture size",
            f"rc={rs.returncode}, warns={rs_warns!r}",
        )
        rd_big = run_takc(takc, ["-d", "-overwrite", "-q", str(single_out), str(decode_tmp)])
        check(
            rd_big.returncode == 0
            and hashlib.sha256(read_wav_pcm(decode_tmp)).hexdigest() == hashlib.sha256(big_pcm).hexdigest(),
            "single-file oversized picture encode decodes bit-exact PCM",
        )

        rf = run_takc(takc, ["-e", "-x", "-p0", "-q", str(big_src), str(big_out)])
        rf_warns = [ln for ln in rf.stderr.splitlines() if "Warning:" in ln and "picture" in ln]
        rf_tot, rf_conv, rf_skip, rf_fail, _, _ = parse_summary(rf.stdout)
        check(
            rf.returncode == 0
            and (rf_tot, rf_conv, rf_skip, rf_fail) == (1, 1, 0, 0)
            and len(rf_warns) == 1
            and "oversized_cover.flac" in rf_warns[0]
            and str(len(big_pic_block)) in rf_warns[0],
            "folder encode emits 1 warning naming file and oversized picture size",
            f"rc={rf.returncode}, summary={rf_tot}/{rf_conv}/{rf_skip}/{rf_fail}, warns={rf_warns!r}",
        )
        big_rt_flac = tmp / "oversized_rt.flac"
        rd_rt = run_takc(takc, ["-d", "-overwrite", "-q", str(big_out / "oversized_cover.takx"), str(big_rt_flac)])
        check(rd_rt.returncode == 0, "oversized picture .takx decodes back to .flac")
        if has_mutagen:
            got_t, got_p = read_with_mutagen(big_rt_flac)
            check(
                got_t == {"ARTIST": ["BigPicArtist"], "TITLE": ["BigPicTrack"]}
                and got_p == [(3, "image/png", "Small Front", 2, 2, 24, 0, small_png)],
                "small picture and tags survive when oversized picture is dropped",
                f"tags={got_t}, pics={len(got_p)}",
            )
        elif has_metaflac:
            mf_t, mf_p = read_with_metaflac(big_rt_flac)
            check(
                mf_t == {"ARTIST": ["BigPicArtist"], "TITLE": ["BigPicTrack"]} and len(mf_p) == 1 and mf_p[0] == small_png,
                "small picture and tags survive (metaflac) when oversized picture is dropped",
            )

        print("\n=== 10. Codex P2 regressions (-tak -lossy, cross-codec --pcm-bits, config hash & -overwrite) ===")
        import math

        def write_wav_pcm_custom(path: Path, sr: int, ch: int, bps: int, n_frames: int) -> bytes:
            pcm = bytearray()
            max_mag = (1 << (bps - 1)) - 1
            for i in range(n_frames):
                t = i / float(sr)
                for c in range(ch):
                    v = (
                        0.45 * math.sin(2.0 * math.pi * (440.0 + 110.0 * c) * t)
                        + 0.25 * math.sin(2.0 * math.pi * (1760.0 + 230.0 * c) * t)
                        + 0.15 * math.sin(2.0 * math.pi * 6200.0 * t)
                    )
                    s = max(-max_mag - 1, min(max_mag, int(round(v * max_mag))))
                    if bps == 16:
                        pcm += struct.pack("<h", s)
                    elif bps == 24:
                        u = s & 0xFFFFFF
                        pcm += bytes((u & 0xFF, (u >> 8) & 0xFF, (u >> 16) & 0xFF))
                    elif bps == 32:
                        pcm += struct.pack("<i", s)
                    else:
                        raise ValueError(f"Unsupported bps={bps}")
            ba = ch * (bps // 8)
            br = sr * ba
            hdr = struct.pack(
                "<4sI4s4sIHHIIHH4sI",
                b"RIFF",
                36 + len(pcm),
                b"WAVE",
                b"fmt ",
                16,
                1,
                ch,
                sr,
                br,
                ba,
                bps,
                b"data",
                len(pcm),
            )
            path.write_bytes(hdr + pcm)
            return bytes(pcm)

        # 10a: -tak -lossy0 verifies against quantized PCM MD5 (not unquantized source).
        lossy_src = tmp / "p2_lossy_src"
        lossy_out = tmp / "p2_lossy_out"
        lossy_src.mkdir()
        write_wav_pcm_custom(lossy_src / "tone24.wav", 44100, 2, 24, 44100)
        rl = run_takc(takc, ["-e", "-tak", "-p0", "-lossy0", "-q", str(lossy_src), str(lossy_out)])
        lt, lc, ls, lf, _, _ = parse_summary(rl.stdout)
        check(
            rl.returncode == 0 and (lt, lc, ls, lf) == (1, 1, 0, 0) and (lossy_out / "tone24.tak").is_file(),
            "folder -tak -lossy0 encodes and passes lossy-aware verification",
            f"rc={rl.returncode}, got {lt}/{lc}/{ls}/{lf}, stderr={rl.stderr.strip()[:200]}",
        )
        rv_l = run_takc(takc, ["--verify", "-q", str(lossy_out)])
        check(rv_l.returncode == 0, "--verify passes on folder -tak -lossy0 output", f"rc={rv_l.returncode}")

        # 10b: cross-codec .takx -> .tak applies --pcm-bits=24 and rejects 32-bit lossless without it.
        x32_wav = tmp / "src32_mono.wav"
        write_wav_pcm_custom(x32_wav, 44100, 1, 32, 22050)
        x32_src = tmp / "p2_x32_src"
        x32_out_ok = tmp / "p2_x32_out_ok"
        x32_out_fail = tmp / "p2_x32_out_fail"
        x32_src.mkdir()
        rx_mk = run_takc(takc, ["-e", "-x", "-p0", "-overwrite", "-q", str(x32_wav), str(x32_src / "mono32.takx")])
        check(rx_mk.returncode == 0, "encoded 32-bit mono source .takx for cross-codec test")
        rx_bad = run_takc(takc, ["-e", "-tak", "-p0", "-q", str(x32_src), str(x32_out_fail)])
        bt, bc, bs, bf, _, _ = parse_summary(rx_bad.stdout)
        check(
            rx_bad.returncode != 0 and (bt, bc, bs, bf) == (1, 0, 0, 1),
            "cross-codec 32-bit .takx -> .tak lossless without --pcm-bits fails cleanly",
            f"rc={rx_bad.returncode}, got {bt}/{bc}/{bs}/{bf}",
        )
        rx_ok = run_takc(takc, ["-e", "-tak", "-p0", "--pcm-bits=24", "-q", str(x32_src), str(x32_out_ok)])
        ot, oc, os_, of, _, _ = parse_summary(rx_ok.stdout)
        check(
            rx_ok.returncode == 0 and (ot, oc, os_, of) == (1, 1, 0, 0) and (x32_out_ok / "mono32.tak").is_file(),
            "cross-codec 32-bit .takx -> .tak with --pcm-bits=24 succeeds",
            f"rc={rx_ok.returncode}, got {ot}/{oc}/{os_}/{of}, stderr={rx_ok.stderr.strip()[:200]}",
        )
        rv_x = run_takc(takc, ["--verify", "-q", str(x32_out_ok)])
        check(rv_x.returncode == 0, "--verify passes on cross-codec 24-bit .tak output")
        dec_x24 = tmp / "mono24_dec.wav"
        rd_x = run_takc(takc, ["-d", "-overwrite", "-q", str(x32_out_ok / "mono32.tak"), str(dec_x24)])
        x_bps = struct.unpack_from("<H", dec_x24.read_bytes(), 34)[0] if rd_x.returncode == 0 and dec_x24.is_file() else 0
        check(rd_x.returncode == 0 and x_bps == 24, "decoded cross-codec .tak is 24-bit WAV", f"bps={x_bps}")

        # 10c: incremental state includes config fingerprint and respects -overwrite.
        cfg_src = tmp / "p2_cfg_src"
        cfg_out = tmp / "p2_cfg_out"
        cfg_src.mkdir()
        cfg_pcm = write_wav_pcm_custom(cfg_src / "track.wav", 44100, 2, 24, 22050)
        cfg_takx = cfg_out / "track.takx"

        rc1 = run_takc(takc, ["-e", "-x", "-p0", "-lossy0", "-q", str(cfg_src), str(cfg_out)])
        c1t, c1c, c1s, c1f, _, _ = parse_summary(rc1.stdout)
        fi1 = run_takc(takc, ["-fi", str(cfg_takx)])
        check(
            rc1.returncode == 0 and (c1t, c1c, c1s, c1f) == (1, 1, 0, 0) and "Psychoacoustic Lossy" in fi1.stdout,
            "config-hash step 1: -x -lossy0 converts and reports Psychoacoustic Lossy",
            f"got {c1t}/{c1c}/{c1s}/{c1f}",
        )
        rc2 = run_takc(takc, ["-e", "-x", "-p0", "-lossy0", "-q", str(cfg_src), str(cfg_out)])
        c2t, c2c, c2s, c2f, _, _ = parse_summary(rc2.stdout)
        check(
            rc2.returncode == 0 and (c2t, c2c, c2s, c2f) == (1, 0, 1, 0),
            "config-hash step 2: identical -x -lossy0 run skips unchanged file",
            f"got {c2t}/{c2c}/{c2s}/{c2f}",
        )
        rc3 = run_takc(takc, ["-e", "-x", "-p0", "-q", str(cfg_src), str(cfg_out)])
        c3t, c3c, c3s, c3f, _, _ = parse_summary(rc3.stdout)
        fi3 = run_takc(takc, ["-fi", str(cfg_takx)])
        dec_cfg = tmp / "cfg_lossless_dec.wav"
        rd_cfg = run_takc(takc, ["-d", "-overwrite", "-q", str(cfg_takx), str(dec_cfg)])
        check(
            rc3.returncode == 0
            and (c3t, c3c, c3s, c3f) == (1, 1, 0, 0)
            and "Psychoacoustic Lossy" not in fi3.stdout
            and rd_cfg.returncode == 0
            and hashlib.sha256(read_wav_pcm(dec_cfg)).hexdigest() == hashlib.sha256(cfg_pcm).hexdigest(),
            "config-hash step 3: switching to lossless re-converts bit-exact without -overwrite",
            f"got {c3t}/{c3c}/{c3s}/{c3f}",
        )
        rc4 = run_takc(takc, ["-e", "-x", "-p0", "-q", str(cfg_src), str(cfg_out)])
        c4t, c4c, c4s, c4f, _, _ = parse_summary(rc4.stdout)
        check(
            rc4.returncode == 0 and (c4t, c4c, c4s, c4f) == (1, 0, 1, 0),
            "config-hash step 4: identical lossless run skips unchanged file",
            f"got {c4t}/{c4c}/{c4s}/{c4f}",
        )
        rc5 = run_takc(takc, ["-e", "-x", "-p0", "-overwrite", "-q", str(cfg_src), str(cfg_out)])
        c5t, c5c, c5s, c5f, _, _ = parse_summary(rc5.stdout)
        check(
            rc5.returncode == 0 and (c5t, c5c, c5s, c5f) == (1, 1, 0, 0),
            "config-hash step 5: -overwrite forces re-conversion even when state matches",
            f"got {c5t}/{c5c}/{c5s}/{c5f}",
        )

        # 10d: untracked existing output files are protected unless -overwrite is passed.
        untr_dir = tmp / "p2_untracked"
        untr_dir.mkdir()
        keep_pcm = write_wav_pcm_custom(untr_dir / "keep.wav", 44100, 2, 16, 11025)
        other_wav = tmp / "other_audio.wav"
        write_wav_16s(other_wav, make_pcm16_stereo(11025, 777))
        keep_takx = untr_dir / "keep.takx"
        r_pre = run_takc(takc, ["-e", "-x", "-p0", "-overwrite", "-q", str(other_wav), str(keep_takx)])
        check(r_pre.returncode == 0 and keep_takx.is_file(), "10d: created unrelated pre-existing keep.takx")
        pre_sha = hashlib.sha256(keep_takx.read_bytes()).hexdigest()

        r_prot = run_takc(takc, ["-e", "-x", "-p0", "-q", str(untr_dir)])
        pt, pc, ps, pf, _, _ = parse_summary(r_prot.stdout)
        check(
            r_prot.returncode != 0
            and (pt, pc, ps, pf) == (1, 0, 0, 1)
            and hashlib.sha256(keep_takx.read_bytes()).hexdigest() == pre_sha,
            "10d: in-place run refuses to overwrite untracked keep.takx without -overwrite",
            f"rc={r_prot.returncode}, got {pt}/{pc}/{ps}/{pf}",
        )
        r_ow = run_takc(takc, ["-e", "-x", "-p0", "-overwrite", "-q", str(untr_dir)])
        owt, owc, ows, owf, _, _ = parse_summary(r_ow.stdout)
        dec_keep = tmp / "keep_dec.wav"
        rd_keep = run_takc(takc, ["-d", "-overwrite", "-q", str(keep_takx), str(dec_keep)])
        check(
            r_ow.returncode == 0
            and (owt, owc, ows, owf) == (1, 1, 0, 0)
            and rd_keep.returncode == 0
            and hashlib.sha256(read_wav_pcm(dec_keep)).hexdigest() == hashlib.sha256(keep_pcm).hexdigest(),
            "10d: in-place run replaces untracked keep.takx with -overwrite",
            f"rc={r_ow.returncode}, got {owt}/{owc}/{ows}/{owf}",
        )

        # 10e: cross-codec -noc forwarding + damaged sidecar + config-hash invalidation.
        orig24 = tmp / "orig24_hyb.wav"
        orig24_pcm = write_wav_pcm_custom(orig24, 44100, 2, 24, 22050)
        hyb_src = tmp / "p2_hyb_src"
        hyb_src.mkdir()
        hyb_takx = hyb_src / "song.takx"
        hyb_takxc = hyb_src / "song.takxc"
        rh_mk = run_takc(takc, ["-e", "-x", "-p0", "-lossy0", "-c", "-overwrite", "-q", str(orig24), str(hyb_takx)])
        check(rh_mk.returncode == 0 and hyb_takx.is_file() and hyb_takxc.is_file(), "10e: created hybrid song.takx + .takxc")
        ref_lossy = tmp / "ref_lossy.wav"
        rl_ref = run_takc(takc, ["-d", "-noc", "-overwrite", "-q", str(hyb_takx), str(ref_lossy)])
        ref_lossy_sha = hashlib.sha256(read_wav_pcm(ref_lossy)).hexdigest() if rl_ref.returncode == 0 else ""
        orig24_sha = hashlib.sha256(orig24_pcm).hexdigest()
        check(rl_ref.returncode == 0 and ref_lossy_sha != orig24_sha, "10e: standalone -noc lossy PCM differs from lossless")

        out_rest = tmp / "p2_hyb_restored"
        r_rest = run_takc(takc, ["-e", "-tak", "-p0", "-q", str(hyb_src), str(out_rest)])
        rt, rc_, rs, rf, _, _ = parse_summary(r_rest.stdout)
        dec_rest = tmp / "dec_rest.wav"
        rd_rest = run_takc(takc, ["-d", "-overwrite", "-q", str(out_rest / "song.tak"), str(dec_rest)])
        check(
            r_rest.returncode == 0
            and (rt, rc_, rs, rf) == (1, 1, 0, 0)
            and rd_rest.returncode == 0
            and hashlib.sha256(read_wav_pcm(dec_rest)).hexdigest() == orig24_sha,
            "10e: cross-codec without -noc restores original lossless PCM via .takxc",
            f"rc={r_rest.returncode}, got {rt}/{rc_}/{rs}/{rf}",
        )

        out_noc = tmp / "p2_hyb_noc"
        r_noc = run_takc(takc, ["-e", "-tak", "-p0", "-noc", "-q", str(hyb_src), str(out_noc)])
        nt, nc, ns, nf, _, _ = parse_summary(r_noc.stdout)
        dec_noc = tmp / "dec_noc.wav"
        rd_noc = run_takc(takc, ["-d", "-overwrite", "-q", str(out_noc / "song.tak"), str(dec_noc)])
        check(
            r_noc.returncode == 0
            and (nt, nc, ns, nf) == (1, 1, 0, 0)
            and rd_noc.returncode == 0
            and hashlib.sha256(read_wav_pcm(dec_noc)).hexdigest() == ref_lossy_sha,
            "10e: cross-codec with -noc produces standalone lossy PCM",
            f"rc={r_noc.returncode}, got {nt}/{nc}/{ns}/{nf}",
        )

        r_re = run_takc(takc, ["-e", "-tak", "-p0", "-noc", "-q", str(hyb_src), str(out_rest)])
        ret, rec, res, ref, _, _ = parse_summary(r_re.stdout)
        dec_re = tmp / "dec_re.wav"
        rd_re = run_takc(takc, ["-d", "-overwrite", "-q", str(out_rest / "song.tak"), str(dec_re)])
        check(
            r_re.returncode == 0
            and (ret, rec, res, ref) == (1, 1, 0, 0)
            and rd_re.returncode == 0
            and hashlib.sha256(read_wav_pcm(dec_re)).hexdigest() == ref_lossy_sha,
            "10e: switching cross-codec run to -noc invalidates config hash and outputs lossy PCM",
            f"rc={r_re.returncode}, got {ret}/{rec}/{res}/{ref}",
        )

        # Save clean sidecar before corrupting it for 10e so 10f can reuse it.
        clean_takxc_bytes = hyb_takxc.read_bytes()

        # Corrupt adjacent .takxc sidecar and confirm -noc still succeeds cleanly.
        raw_c = bytearray(clean_takxc_bytes)
        raw_c[len(raw_c) // 2] ^= 0xFF
        hyb_takxc.write_bytes(bytes(raw_c))
        out_dmg = tmp / "p2_hyb_dmg_noc"
        r_dmg = run_takc(takc, ["-e", "-tak", "-p0", "-noc", "-q", str(hyb_src), str(out_dmg)])
        dt, dc, ds, df, _, _ = parse_summary(r_dmg.stdout)
        dec_dmg = tmp / "dec_dmg.wav"
        rd_dmg = run_takc(takc, ["-d", "-overwrite", "-q", str(out_dmg / "song.tak"), str(dec_dmg)])
        check(
            r_dmg.returncode == 0
            and (dt, dc, ds, df) == (1, 1, 0, 0)
            and rd_dmg.returncode == 0
            and hashlib.sha256(read_wav_pcm(dec_dmg)).hexdigest() == ref_lossy_sha,
            "10e: cross-codec -noc succeeds despite corrupted adjacent .takxc sidecar",
            f"rc={r_dmg.returncode}, got {dt}/{dc}/{ds}/{df}",
        )

        # 10f: adding/removing an adjacent correction sidecar invalidates incremental state.
        sc_src = tmp / "p2_sc_src"
        sc_out = tmp / "p2_sc_out"
        sc_src.mkdir()
        shutil.copy2(hyb_takx, sc_src / "song.takx")
        sc_sc = sc_src / "song.takxc"
        sc_dec = tmp / "sc_dec.wav"

        r_sc1 = run_takc(takc, ["-e", "-tak", "-p0", "-q", str(sc_src), str(sc_out)])
        s1t, s1c, s1s, s1f, _, _ = parse_summary(r_sc1.stdout)
        rd_sc1 = run_takc(takc, ["-d", "-overwrite", "-q", str(sc_out / "song.tak"), str(sc_dec)])
        check(
            r_sc1.returncode == 0
            and (s1t, s1c, s1s, s1f) == (1, 1, 0, 0)
            and rd_sc1.returncode == 0
            and hashlib.sha256(read_wav_pcm(sc_dec)).hexdigest() == ref_lossy_sha,
            "10f: initial convert without sidecar writes lossy PCM",
            f"rc={r_sc1.returncode}, got {s1t}/{s1c}/{s1s}/{s1f}",
        )
        r_sc2 = run_takc(takc, ["-e", "-tak", "-p0", "-q", str(sc_src), str(sc_out)])
        s2t, s2c, s2s, s2f, _, _ = parse_summary(r_sc2.stdout)
        check(
            r_sc2.returncode == 0 and (s2t, s2c, s2s, s2f) == (1, 0, 1, 0),
            "10f: rerun without sidecar change skips unchanged file",
            f"rc={r_sc2.returncode}, got {s2t}/{s2c}/{s2s}/{s2f}",
        )
        sc_sc.write_bytes(clean_takxc_bytes)
        r_sc3 = run_takc(takc, ["-e", "-tak", "-p0", "-q", str(sc_src), str(sc_out)])
        s3t, s3c, s3s, s3f, _, _ = parse_summary(r_sc3.stdout)
        rd_sc3 = run_takc(takc, ["-d", "-overwrite", "-q", str(sc_out / "song.tak"), str(sc_dec)])
        check(
            r_sc3.returncode == 0
            and (s3t, s3c, s3s, s3f) == (1, 1, 0, 0)
            and rd_sc3.returncode == 0
            and hashlib.sha256(read_wav_pcm(sc_dec)).hexdigest() == orig24_sha,
            "10f: adding .takxc sidecar invalidates state and restores lossless PCM",
            f"rc={r_sc3.returncode}, got {s3t}/{s3c}/{s3s}/{s3f}",
        )
        sc_sc.unlink()
        r_sc4 = run_takc(takc, ["-e", "-tak", "-p0", "-q", str(sc_src), str(sc_out)])
        s4t, s4c, s4s, s4f, _, _ = parse_summary(r_sc4.stdout)
        rd_sc4 = run_takc(takc, ["-d", "-overwrite", "-q", str(sc_out / "song.tak"), str(sc_dec)])
        check(
            r_sc4.returncode == 0
            and (s4t, s4c, s4s, s4f) == (1, 1, 0, 0)
            and rd_sc4.returncode == 0
            and hashlib.sha256(read_wav_pcm(sc_dec)).hexdigest() == ref_lossy_sha,
            "10f: removing .takxc sidecar invalidates state and writes lossy PCM",
            f"rc={r_sc4.returncode}, got {s4t}/{s4c}/{s4s}/{s4f}",
        )

        # 10g: inaccessible directories fail --verify and -e on non-root POSIX.
        if os.name != "nt" and hasattr(os, "geteuid") and os.geteuid() != 0:
            perm_root = tmp / "p2_perm_root"
            perm_sub = perm_root / "locked_sub"
            perm_sub.mkdir(parents=True)
            shutil.copy2(hyb_takx, perm_sub / "song.takx")
            shutil.copy2(hyb_takx, perm_root / "ok.takx")
            try:
                os.chmod(perm_sub, 0o000)
                rv_sub = run_takc(takc, ["--verify", "-q", str(perm_root)])
                vst, vso, vsf, _, vsf2 = parse_verify_summary(rv_sub.stdout)
                check(
                    rv_sub.returncode != 0 and vst == 1 and vso == 1 and vsf == 1 and vsf2 == 1,
                    "10g: --verify reports inaccessible nested dir as failure while verifying readable sibling",
                    f"rc={rv_sub.returncode}, got {vst}/{vso}/{vsf}/{vsf2}, stderr={rv_sub.stderr.strip()[:200]}",
                )
            finally:
                os.chmod(perm_sub, 0o700)
            try:
                os.chmod(perm_root, 0o000)
                rv_root = run_takc(takc, ["--verify", "-q", str(perm_root)])
                vrt, vro, vrf, _, vrf2 = parse_verify_summary(rv_root.stdout)
                check(
                    rv_root.returncode != 0 and vrt == 0 and vro == 0 and vrf == 1 and vrf2 == 1,
                    "10g: --verify reports inaccessible root dir as failure",
                    f"rc={rv_root.returncode}, got {vrt}/{vro}/{vrf}/{vrf2}, stderr={rv_root.stderr.strip()[:200]}",
                )
            finally:
                os.chmod(perm_root, 0o700)
        else:
            print("  [SKIP] 10g: inaccessible directory chmod 000 check skipped on Windows/root")

        # 10h: source path identity bound in incremental state (switching input folders).
        src_a = tmp / "p2_src_a"
        src_b = tmp / "p2_src_b"
        out_ab = tmp / "p2_out_ab"
        src_a.mkdir()
        src_b.mkdir()
        pcm_a = make_pcm16_stereo(11025, 901)
        pcm_b = make_pcm16_stereo(11025, 902)
        wav_a = src_a / "track.wav"
        wav_b = src_b / "track.wav"
        write_wav_16s(wav_a, pcm_a)
        write_wav_16s(wav_b, pcm_b)
        same_ns = 1_700_000_000_000_000_000
        os.utime(wav_a, ns=(same_ns, same_ns))
        os.utime(wav_b, ns=(same_ns, same_ns))
        sha_a = hashlib.sha256(pcm_a).hexdigest()
        sha_b = hashlib.sha256(pcm_b).hexdigest()
        assert wav_a.stat().st_size == wav_b.stat().st_size and sha_a != sha_b

        dec_ab = tmp / "dec_ab.wav"
        ra1 = run_takc(takc, ["-e", "-x", "-p0", "-q", str(src_a), str(out_ab)])
        a1t, a1c, a1s, a1f, _, _ = parse_summary(ra1.stdout)
        rda1 = run_takc(takc, ["-d", "-overwrite", "-q", str(out_ab / "track.takx"), str(dec_ab)])
        check(
            ra1.returncode == 0
            and (a1t, a1c, a1s, a1f) == (1, 1, 0, 0)
            and rda1.returncode == 0
            and hashlib.sha256(read_wav_pcm(dec_ab)).hexdigest() == sha_a,
            "10h: initial convert from src_a matches src_a PCM",
            f"rc={ra1.returncode}, got {a1t}/{a1c}/{a1s}/{a1f}",
        )
        ra2 = run_takc(takc, ["-e", "-x", "-p0", "-q", str(src_a), str(out_ab)])
        a2t, a2c, a2s, a2f, _, _ = parse_summary(ra2.stdout)
        check(
            ra2.returncode == 0 and (a2t, a2c, a2s, a2f) == (1, 0, 1, 0),
            "10h: rerun from src_a skips unchanged file",
            f"rc={ra2.returncode}, got {a2t}/{a2c}/{a2s}/{a2f}",
        )
        rb1 = run_takc(takc, ["-e", "-x", "-p0", "-q", str(src_b), str(out_ab)])
        b1t, b1c, b1s, b1f, _, _ = parse_summary(rb1.stdout)
        rdb1 = run_takc(takc, ["-d", "-overwrite", "-q", str(out_ab / "track.takx"), str(dec_ab)])
        check(
            rb1.returncode == 0
            and (b1t, b1c, b1s, b1f) == (1, 1, 0, 0)
            and rdb1.returncode == 0
            and hashlib.sha256(read_wav_pcm(dec_ab)).hexdigest() == sha_b,
            "10h: switching to src_b (same name/size/mtime) re-converts to src_b PCM",
            f"rc={rb1.returncode}, got {b1t}/{b1c}/{b1s}/{b1f}",
        )
        rb2 = run_takc(takc, ["-e", "-x", "-p0", "-q", str(src_b), str(out_ab)])
        b2t, b2c, b2s, b2f, _, _ = parse_summary(rb2.stdout)
        check(
            rb2.returncode == 0 and (b2t, b2c, b2s, b2f) == (1, 0, 1, 0),
            "10h: rerun from src_b skips unchanged file",
            f"rc={rb2.returncode}, got {b2t}/{b2c}/{b2s}/{b2f}",
        )

        print("\n=== 11. Refused options, empty folders, moved libraries & pictures over the shared limit ===")
        good = out_ab / "track.takx"
        damaged = tmp / "damaged.takx"
        damaged_bytes = bytearray(good.read_bytes())
        damaged_bytes[len(damaged_bytes) // 2] ^= 0x55
        damaged.write_bytes(bytes(damaged_bytes))

        # 11a: a verify that would check only part of a file must not report it as good.
        r = run_takc(takc, ["--verify", "--seek=0:64", str(damaged)])
        check(
            r.returncode == 1 and "--seek" in r.stderr and "OK" not in r.stdout,
            "11a: --verify refuses --seek",
            f"rc={r.returncode}, stderr={r.stderr.strip()[:120]!r}",
        )
        r = run_takc(takc, ["-t", "--seek=0:64", str(out_ab)])
        check(r.returncode == 1 and "--seek" in r.stderr, "11a: -t --seek on a folder is refused", f"rc={r.returncode}")

        # 11b: one correction file cannot belong to a whole folder.
        for mode in (["--verify"], ["-t"], ["-e", "-x"]):
            r = run_takc(takc, [*mode, f"-c={tmp / 'missing.takxc'}", str(out_ab)])
            check(
                r.returncode == 1 and "-c=<path>" in r.stderr,
                f"11b: {' '.join(mode)} <folder> refuses -c=<path>",
                f"rc={r.returncode}, stderr={r.stderr.strip()[:120]!r}",
            )

        # another output format must not silently become .takx.
        other_out = tmp / "other_format"
        for opt in ("--out-format=flac", "-f=wav"):
            r = run_takc(takc, ["-e", opt, str(out_ab), str(other_out)])
            check(
                r.returncode == 1 and "folder conversion writes" in r.stderr and not other_out.exists(),
                f"11b: -e {opt} <folder> is refused",
                f"rc={r.returncode}, stderr={r.stderr.strip()[:120]!r}",
            )

        # One format cannot describe a whole folder: on a second run it would take the results for sources.
        for mode in (["--verify"], ["-e", "-x"]):
            r = run_takc(takc, [*mode, "--in-format=wav", str(out_ab)])
            check(
                r.returncode == 1 and "--in-format" in r.stderr,
                f"11b: {' '.join(mode)} --in-format <folder> is refused",
                f"rc={r.returncode}, stderr={r.stderr.strip()[:120]!r}",
            )

        # 11c: nothing to do is not success.
        no_audio = tmp / "no_audio"
        no_audio.mkdir()
        (no_audio / "notes.txt").write_text("no audio here", encoding="utf-8")
        r = run_takc(takc, ["--verify", str(no_audio)])
        check(
            r.returncode == 1 and "no .takx or .tak file" in r.stderr,
            "11c: --verify on a folder without .takx/.tak files says so and exits 1",
            f"rc={r.returncode}, stderr={r.stderr.strip()[:120]!r}",
        )
        r = run_takc(takc, ["-e", "-x", str(no_audio), str(tmp / "no_audio_out")])
        check(
            r.returncode == 1 and "no supported audio file" in r.stderr and not (tmp / "no_audio_out").exists(),
            "11c: converting a folder without audio files says so and exits 1",
            f"rc={r.returncode}, stderr={r.stderr.strip()[:120]!r}",
        )

        # 11d: moving both folders converts nothing again; a changed file is still noticed there.
        lib_old = tmp / "lib_old"
        lib_new = tmp / "lib_new"
        (lib_old / "src" / "disc 1").mkdir(parents=True)
        for i in range(3):
            write_wav_16s(lib_old / "src" / "disc 1" / f"{i}.wav", make_pcm16_stereo(4096, 1100 + i))
        conv = ["-e", "-x", "-p0", "-q"]
        r = run_takc(takc, [*conv, str(lib_old / "src"), str(lib_old / "out")])
        check(r.returncode == 0 and parse_summary(r.stdout)[:4] == (3, 3, 0, 0), "11d: library converted once")
        lib_old.rename(lib_new)
        for attempt in ("first", "second"):
            r = run_takc(takc, [*conv, str(lib_new / "src"), str(lib_new / "out")])
            check(
                r.returncode == 0 and parse_summary(r.stdout)[:4] == (3, 0, 3, 0),
                f"11d: {attempt} run after moving the library converts nothing",
                f"rc={r.returncode}, got {parse_summary(r.stdout)[:4]}",
            )
        write_wav_16s(lib_new / "src" / "disc 1" / "1.wav", make_pcm16_stereo(5000, 1200))
        r = run_takc(takc, [*conv, str(lib_new / "src"), str(lib_new / "out")])
        check(
            r.returncode == 0 and parse_summary(r.stdout)[:4] == (3, 1, 2, 0),
            "11d: a file changed after the move is converted again",
            f"rc={r.returncode}, got {parse_summary(r.stdout)[:4]}",
        )

        # 11e: two pictures that fit alone but not together: the second is dropped with one warning.
        two_src = tmp / "two_pic_src"
        two_src.mkdir()
        two_flac = two_src / "two_covers.flac"
        first_png = b"\x01" * (7 * 1024 * 1024)
        second_png = b"\x02" * (7 * 1024 * 1024 + 512)
        first_block = build_picture_block(3, "image/png", "Front", 4, 4, 24, 0, first_png)
        second_block = build_picture_block(4, "image/png", "Back", 4, 4, 24, 0, second_png)
        write_flac_16s_verbatim(
            two_flac,
            make_pcm16_stereo(2048, 1300),
            tags=[("TITLE", "TwoCovers")],
            picture_blocks=[first_block, second_block],
        )
        for label, args in (
            ("single file", ["-e", "-x", "-p0", "-q", str(two_flac), str(tmp / "two_covers.takx")]),
            ("folder", ["-e", "-x", "-p0", "-q", str(two_src), str(tmp / "two_pic_out")]),
        ):
            r = run_takc(takc, args)
            warns = [ln for ln in r.stderr.splitlines() if "Warning:" in ln]
            check(
                r.returncode == 0
                and len(warns) == 1
                and "two_covers.flac" in warns[0]
                and f"{len(second_block)} bytes" in warns[0]
                and str(len(first_block)) not in warns[0],
                f"11e: {label}: one warning names the file and the picture that did not fit",
                f"rc={r.returncode}, warns={warns!r}",
            )
        two_rt = tmp / "two_covers_rt.flac"
        r = run_takc(takc, ["-d", "-overwrite", "-q", str(tmp / "two_pic_out" / "two_covers.takx"), str(two_rt)])
        check(r.returncode == 0, "11e: the converted file decodes back to .flac")
        if has_mutagen:
            got_t, got_p = read_with_mutagen(two_rt)
            check(
                got_t == {"TITLE": ["TwoCovers"]} and len(got_p) == 1 and got_p[0][2] == "Front" and got_p[0][-1] == first_png,
                "11e: the first picture and the tags are kept",
                f"tags={got_t}, pics={len(got_p)}",
            )

        # 11f: the correction file of an older .takx must not end up beside a new one.
        corr_src = tmp / "corr_src"
        corr_out = tmp / "corr_out"
        corr_src.mkdir()
        corr_out.mkdir()
        write_wav_16s(corr_src / "song.wav", make_pcm16_stereo(8192, 1400))
        old_wav = tmp / "corr_old.wav"
        write_wav_16s(old_wav, make_pcm16_stereo(8192, 1401))
        old_takx = corr_out / "song.takx"
        r = run_takc(takc, ["-e", "-x", "-lossy0", "-c", "-q", str(old_wav), str(old_takx)])
        old_pair = {p.name: p.read_bytes() for p in corr_out.iterdir()}
        check(r.returncode == 0 and set(old_pair) == {"song.takx", "song.takxc"}, "11f: older hybrid pair created")
        convert = ["-e", "-x", "-lossy0", "-overwrite", "-q", str(corr_src), str(corr_out)]
        r = run_takc(takc, convert)
        check(
            r.returncode == 1
            and "song.takxc" in r.stderr
            and {p.name: p.read_bytes() for p in corr_out.iterdir()} == old_pair,
            "11f: the pair is reported and left as it was",
            f"rc={r.returncode}, stderr={r.stderr.strip()[:160]!r}",
        )
        (corr_out / "song.takxc").unlink()
        r = run_takc(takc, convert)
        r_verify = run_takc(takc, ["--verify", "-q", str(corr_out)])
        check(
            r.returncode == 0 and r_verify.returncode == 0,
            "11f: without the old correction file it converts, and the result verifies",
            f"rc={r.returncode}, verify rc={r_verify.returncode}",
        )

    print(f"\nSummary: {passed} passed, {failed} failed")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
