#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""End-to-end verification suite for cover art and multi-valued tag preservation.

Round-trips FLAC (front/back cover pictures + multi-valued UTF-8 VorbisComments)
through TAK-X (.takx) and back to FLAC, validates with an independent reader
(`mutagen` and/or `metaflac`), and checks backward compatibility with older
`takc` binaries and `tests/reference_decoder.py`.
"""
from __future__ import annotations

import argparse
import base64
import hashlib
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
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


def make_minimal_png(width: int = 2, height: int = 2) -> bytes:
    """Create a valid minimal RGB PNG image."""
    def chunk(ctype: bytes, payload: bytes) -> bytes:
        crc = zlib.crc32(ctype + payload) & 0xFFFFFFFF
        return struct.pack(">I4s", len(payload), ctype) + payload + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    rows = bytearray()
    for y in range(height):
        rows.append(0)  # filter type None
        for x in range(width):
            rows.extend(((x * 110) & 0xFF, (y * 90) & 0xFF, 200))
    idat = zlib.compress(bytes(rows))
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")


def make_minimal_jpeg() -> bytes:
    """Create a minimal valid JFIF/JPEG marker stream for binary picture round-trip testing."""
    return (
        b"\xFF\xD8\xFF\xE0\x00\x10JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00"
        b"\xFF\xDB\x00\x43\x00" + bytes([16] * 64)
        + b"\xFF\xC0\x00\x0B\x08\x00\x01\x00\x01\x01\x01\x11\x00"
        + b"\xFF\xDA\x00\x08\x01\x01\x00\x00\x3F\x00\xD2\xCF\x20\xFF\xD9"
    )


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


def make_pcm16_stereo(n_frames: int = 4096, sr: int = 44100) -> bytes:
    out = bytearray(n_frames * 4)
    two_pi_sr = 2.0 * math.pi / sr
    for i in range(n_frames):
        t = two_pi_sr * i
        lv = int(round(12000.0 * math.sin(330.0 * t) + 4000.0 * math.sin(990.0 * t)))
        rv = int(round(11500.0 * math.cos(330.0 * t) + 3800.0 * math.sin(660.0 * t)))
        struct.pack_into("<hh", out, i * 4, lv, rv)
    return bytes(out)


def write_flac_with_metadata(
    path: Path,
    pcm_le: bytes,
    tags: list[tuple[str, str]],
    picture_blocks: list[bytes],
    sr: int = 44100,
) -> None:
    n_frames = len(pcm_le) // 4
    ch = 2
    bps = 16
    bs = 1024
    md5_digest = hashlib.md5(pcm_le).digest()
    packed = (sr << 44) | ((ch - 1) << 41) | ((bps - 1) << 36) | n_frames
    streaminfo = struct.pack(">HH", bs, bs) + b"\x00\x00\x00\x00\x00\x00" + packed.to_bytes(8, "big") + md5_digest

    extra: list[tuple[int, bytes]] = []
    if tags:
        vendor = b"takx-tag-test"
        vc = bytearray(struct.pack("<I", len(vendor)) + vendor + struct.pack("<I", len(tags)))
        for k, v in tags:
            entry = f"{k}={v}".encode("utf-8")
            vc += struct.pack("<I", len(entry)) + entry
        extra.append((4, bytes(vc)))
    for pb in picture_blocks:
        extra.append((6, pb))

    out = bytearray(b"fLaC")
    out += bytes([0x00 if extra else 0x80]) + len(streaminfo).to_bytes(3, "big") + streaminfo
    for idx, (btype, payload) in enumerate(extra):
        is_last = 0x80 if (idx + 1 == len(extra)) else 0x00
        out += bytes([is_last | btype]) + len(payload).to_bytes(3, "big") + payload

    sr_code = {44100: 0b1001, 48000: 0b1010}.get(sr, 0b1001)
    pos = 0
    fno = 0
    while pos < n_frames:
        cur_bs = min(bs, n_frames - pos)
        hdr = bytearray(struct.pack(">HBB", 0xFFF8, (0b0111 << 4) | sr_code, ((ch - 1) << 4) | (0b100 << 1)))
        hdr.append(fno & 0x7F)
        hdr += struct.pack(">H", cur_bs - 1)
        hdr.append(crc8_flac(hdr))
        samples = struct.unpack_from(f"<{cur_bs * 2}h", pcm_le, pos * 4)
        frame = bytearray(hdr)
        frame.append(0x02)
        frame += struct.pack(f">{cur_bs}h", *samples[0::2])
        frame.append(0x02)
        frame += struct.pack(f">{cur_bs}h", *samples[1::2])
        frame += struct.pack(">H", crc16_flac(frame))
        out += frame
        pos += cur_bs
        fno += 1

    path.write_bytes(bytes(out))


def write_wav_16s(path: Path, pcm_le: bytes, sr: int = 44100) -> None:
    dlen = len(pcm_le)
    fmt = struct.pack("<HHIIHH", 1, 2, sr, sr * 4, 4, 16)
    path.write_bytes(
        struct.pack("<4sI4s", b"RIFF", 4 + 8 + len(fmt) + 8 + dlen, b"WAVE")
        + struct.pack("<4sI", b"fmt ", len(fmt))
        + fmt
        + struct.pack("<4sI", b"data", dlen)
        + pcm_le
    )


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


def run_cmd(cmd: list[str]) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")


def read_with_mutagen(path: Path) -> tuple[dict[str, list[str]], list[tuple]]:
    from mutagen.flac import FLAC

    af = FLAC(str(path))
    tags: dict[str, list[str]] = {}
    if af.tags:
        for k in af.tags.keys():
            tags[k.upper()] = list(af.tags[k])
    pics = [
        (p.type, p.mime, p.desc, p.width, p.height, p.depth, p.colors, bytes(p.data))
        for p in af.pictures
    ]
    return tags, pics


def read_with_metaflac(path: Path) -> tuple[dict[str, list[str]], list[bytes]]:
    r = run_cmd(["metaflac", "--export-tags-to=-", str(path)])
    if r.returncode != 0:
        raise RuntimeError(f"metaflac --export-tags-to=- failed: {r.stderr}")
    tags: dict[str, list[str]] = {}
    for line in r.stdout.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            tags.setdefault(k.upper(), []).append(v)
    rp = subprocess.run(
        ["metaflac", "--export-picture-to=-", str(path)],
        capture_output=True,
    )
    pics = [rp.stdout] if rp.returncode == 0 and rp.stdout else []
    return tags, pics


FAKE_FFMPEG = '''#!{python}
import struct, sys

def box(kind, payload):
    return struct.pack(">I", 8 + len(payload)) + kind + payload

def synchsafe(n):
    return bytes([(n >> 21) & 127, (n >> 14) & 127, (n >> 7) & 127, n & 127])

out = sys.argv[-1]
if out == "-version":
    sys.exit(0)
with open(out, "wb") as f:
    if out.endswith(".mp3"):
        frame = b"TPE1" + synchsafe(2) + b"\\0\\0" + b"\\3X"
        f.write(b"ID3\\4\\0\\0" + synchsafe(len(frame)) + frame)
        f.truncate(f.tell() + {audio_bytes})
    else:
        f.write(struct.pack(">I", 8 + {audio_bytes}) + b"mdat")
        f.seek({audio_bytes}, 1)
        art = box(b"\\xa9ART", box(b"data", struct.pack(">II", 1, 0) + b"X"))
        f.write(box(b"moov", box(b"udta", box(b"meta", bytes(4) + box(b"ilst", art)))))
'''


def main() -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    parser = argparse.ArgumentParser()
    parser.add_argument("takc_pos", nargs="?", default=None)
    parser.add_argument("--takc", dest="takc_opt", default=None)
    parser.add_argument("--old-takc", dest="old_takc", default=os.environ.get("OLD_TAKC_BIN"))
    parser.add_argument("--require-independent-reader", action="store_true")
    parser.add_argument("--require-both-readers", action="store_true")
    parser.add_argument("--require-old-takc", action="store_true")
    parser.add_argument("--require-ffmpeg-export", action="store_true")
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
    if ns.require_both_readers and not (has_mutagen and has_metaflac):
        print(
            f"[FAIL] --require-both-readers set, but missing reader(s) "
            f"(mutagen={has_mutagen}, metaflac={has_metaflac})"
        )
        return 1
    if ns.require_old_takc and (not ns.old_takc or not os.path.exists(ns.old_takc)):
        print(f"[FAIL] --require-old-takc set, but binary not found: {ns.old_takc!r}")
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

    with tempfile.TemporaryDirectory(prefix="takx_cover_") as tmp_str:
        tmp = Path(tmp_str)
        pcm = make_pcm16_stereo(4096, 44100)
        pcm_sha = hashlib.sha256(pcm).hexdigest()

        front_png = make_minimal_png(2, 2)
        back_jpg = make_minimal_jpeg()
        pic_front_raw = build_picture_block(3, "image/png", "Front Cover — 日本語", 2, 2, 24, 0, front_png)
        pic_back_raw = build_picture_block(4, "image/jpeg", "Back", 1, 1, 24, 0, back_jpg)
        front_b64 = base64.b64encode(pic_front_raw).decode("ascii")
        back_b64 = base64.b64encode(pic_back_raw).decode("ascii")

        src_tags: list[tuple[str, str]] = [
            ("ARTIST", "Alice"),
            ("ARTIST", "Bob"),
            ("ARTIST", "Charlène"),
            ("GENRE", "Jazz"),
            ("GENRE", "Fusion"),
            ("GENRE", "Live"),
            ("TITLE", "Track = One"),
            ("ALBUM", "アルバム"),
            ("COMMENT", "Line 1"),
            ("COMMENT", "Line 2"),
        ]
        expected_tags: dict[str, list[str]] = {}
        for k, v in src_tags:
            expected_tags.setdefault(k.upper(), []).append(v)

        expected_pics = [
            (3, "image/png", "Front Cover — 日本語", 2, 2, 24, 0, front_png),
            (4, "image/jpeg", "Back", 1, 1, 24, 0, back_jpg),
        ]

        src_flac = tmp / "src.flac"
        mid_takx = tmp / "mid.takx"
        out_flac = tmp / "out.flac"
        dec_wav = tmp / "dec.wav"

        write_flac_with_metadata(src_flac, pcm, src_tags, [pic_front_raw, pic_back_raw])

        print("=== 1. FLAC -> TAK-X -> FLAC round-trip (default auto backend) ===")
        r_enc = run_cmd([takc, "-e", "-x", "-p2", "-overwrite", "-q", str(src_flac), str(mid_takx)])
        check(r_enc.returncode == 0 and mid_takx.is_file(), "FLAC -> TAK-X encode succeeds", r_enc.stderr.strip()[:160])

        r_dec_fl = run_cmd([takc, "-d", "-overwrite", "-q", str(mid_takx), str(out_flac)])
        check(r_dec_fl.returncode == 0 and out_flac.is_file(), "TAK-X -> FLAC decode succeeds", r_dec_fl.stderr.strip()[:160])

        r_dec_wav = run_cmd([takc, "-d", "-overwrite", "-q", str(out_flac), str(dec_wav)])
        if r_dec_wav.returncode != 0:
            # Direct FLAC -> WAV via takc: encode to temp takx then decode to WAV
            tmp_tx2 = tmp / "rt2.takx"
            re2 = run_cmd([takc, "-e", "-x", "-p0", "-overwrite", "-q", str(out_flac), str(tmp_tx2)])
            r_dec_wav = run_cmd([takc, "-d", "-overwrite", "-q", str(tmp_tx2), str(dec_wav)]) if re2.returncode == 0 else re2
        check(
            r_dec_wav.returncode == 0 and hashlib.sha256(read_wav_pcm(dec_wav)).hexdigest() == pcm_sha,
            "round-tripped FLAC preserves exact PCM SHA-256",
        )

        print("\n=== 2. Independent reader verification (mutagen / metaflac) ===")
        if has_mutagen:
            src_m_tags, src_m_pics = read_with_mutagen(src_flac)
            out_m_tags, out_m_pics = read_with_mutagen(out_flac)
            check(src_m_tags == expected_tags, "mutagen confirms source FLAC tags match fixture")
            check(src_m_pics == expected_pics, "mutagen confirms source FLAC pictures match fixture")
            check(out_m_tags == expected_tags, "mutagen confirms round-tripped tags match identically", f"got={out_m_tags}")
            check(out_m_pics == expected_pics, "mutagen confirms all picture bytes & metadata match identically", f"count={len(out_m_pics)}")
        else:
            print("  [SKIP] mutagen not installed")

        if has_metaflac:
            out_mf_tags, out_mf_pics = read_with_metaflac(out_flac)
            check(out_mf_tags == expected_tags, "metaflac confirms round-tripped tags match identically", f"got={out_mf_tags}")
            check(len(out_mf_pics) == 1 and out_mf_pics[0] == front_png, "metaflac extracts byte-identical front cover PNG")
        else:
            print("  [SKIP] metaflac not installed")

        print("\n=== 3. -fi output formatting (concise picture summary + multi-valued tags) ===")
        for label, target in [("TAK-X", mid_takx), ("FLAC", out_flac)]:
            rfi = run_cmd([takc, "-fi", str(target)])
            check(rfi.returncode == 0, f"-fi succeeds on {label}")
            check(
                "ARTIST = Alice" in rfi.stdout and "ARTIST = Bob" in rfi.stdout and "ARTIST = Charlène" in rfi.stdout,
                f"-fi displays all multi-valued ARTIST entries on {label}",
            )
            check(
                "METADATA_BLOCK_PICTURE = <embedded picture:" in rfi.stdout
                and front_b64 not in rfi.stdout
                and back_b64 not in rfi.stdout,
                f"-fi summarizes pictures without dumping raw base64 on {label}",
            )

        print("\n=== 4. Backward compatibility with older takc & reference_decoder.py ===")
        if ns.old_takc and os.path.exists(ns.old_takc):
            old_wav = tmp / "old_dec.wav"
            ro_t = run_cmd([ns.old_takc, "-t", "-q", str(mid_takx)])
            ro_d = run_cmd([ns.old_takc, "-d", "-overwrite", "-q", str(mid_takx), str(old_wav)])
            check(ro_t.returncode == 0, f"older takc -t passes ({os.path.basename(ns.old_takc)})", ro_t.stderr.strip()[:160])
            check(
                ro_d.returncode == 0 and hashlib.sha256(read_wav_pcm(old_wav)).hexdigest() == pcm_sha,
                "older takc -d decodes exact PCM SHA-256",
            )
        else:
            print("  [SKIP] --old-takc not provided")

        ref_dec = Path(ROOT) / "tests" / "reference_decoder.py"
        if ref_dec.is_file():
            ref_wav = tmp / "ref_dec.wav"
            rr = run_cmd([sys.executable, str(ref_dec), str(mid_takx), str(ref_wav)])
            check(
                rr.returncode == 0 and ref_wav.is_file() and hashlib.sha256(read_wav_pcm(ref_wav)).hexdigest() == pcm_sha,
                "reference_decoder.py decodes tagged TAK-X with exact PCM SHA-256",
                rr.stderr.strip()[:160],
            )

        print("\n=== 5. Repeated -tt CLI flags round-trip multi-valued tags ===")
        src_wav = tmp / "cli_tags.wav"
        cli_takx = tmp / "cli_tags.takx"
        cli_flac = tmp / "cli_tags.flac"
        write_wav_16s(src_wav, pcm)
        rc1 = run_cmd(
            [
                takc, "-e", "-x", "-p0",
                "-tt", "ARTIST=One",
                "-tt", "ARTIST=Two",
                "-tt", "artist=Three",
                "-tt", "TITLE=CLI Multi",
                "-overwrite", "-q", str(src_wav), str(cli_takx),
            ]
        )
        rc2 = run_cmd([takc, "-d", "-overwrite", "-q", str(cli_takx), str(cli_flac)])
        check(rc1.returncode == 0 and rc2.returncode == 0, "repeated -tt WAV -> TAK-X -> FLAC succeeds")
        if has_mutagen:
            cli_tags, _ = read_with_mutagen(cli_flac)
            check(
                cli_tags == {"ARTIST": ["One", "Two", "Three"], "TITLE": ["CLI Multi"]},
                "mutagen confirms repeated -tt CLI flags preserved as multi-valued VorbisComments",
                f"got={cli_tags}",
            )

        print("\n=== 6. Malformed FLAC PICTURE block does not crash decoding ===")
        bad_pic_flac = tmp / "bad_pic.flac"
        bad_pic_takx = tmp / "bad_pic.takx"
        bad_pic_bytes = struct.pack(">III", 3, 999999, 123456) + b"trunc"
        write_flac_with_metadata(bad_pic_flac, pcm, [("TITLE", "Still Decodes")], [bad_pic_bytes])
        rb = run_cmd([takc, "-e", "-x", "-p0", "--backend=native", "-overwrite", "-q", str(bad_pic_flac), str(bad_pic_takx)])
        check(rb.returncode == 0 and bad_pic_takx.is_file(), "malformed PICTURE block skipped safely without crash", rb.stderr.strip()[:160])

        print("\n=== 7. Large cover picture (>100 KiB) does not break FFmpeg MP3 export ===")
        if shutil.which("ffmpeg") is not None:
            enc_probe = run_cmd(["ffmpeg", "-hide_banner", "-encoders"])
            if "libmp3lame" in enc_probe.stdout:
                big_img = make_minimal_jpeg() + (b"\x00" * 120_000)
                big_pic_raw = build_picture_block(3, "image/jpeg", "Large Cover", 1, 1, 24, 0, big_img)
                big_flac = tmp / "big_pic.flac"
                big_takx = tmp / "big_pic.takx"
                big_mp3 = tmp / "big_pic.mp3"
                write_flac_with_metadata(big_flac, pcm, [("TITLE", "BigCoverTrack")], [big_pic_raw])
                re_big = run_cmd([takc, "-e", "-x", "-p0", "--backend=native", "-overwrite", "-q", str(big_flac), str(big_takx)])
                rd_big = run_cmd([takc, "-d", "-overwrite", "-q", str(big_takx), str(big_mp3)])
                check(
                    re_big.returncode == 0 and rd_big.returncode == 0 and big_mp3.is_file() and big_mp3.stat().st_size > 0,
                    "TAK-X with 120 KiB cover picture exports cleanly to MP3 via FFmpeg",
                    (re_big.stderr + rd_big.stderr).strip()[:200],
                )
            else:
                print("  [SKIP] ffmpeg missing libmp3lame encoder")
        else:
            print("  [SKIP] ffmpeg not installed")

        print("\n=== 8. Many distinct VorbisComments merge case-insensitively without stalling ===")
        many_tags = [(f"K{i:05d}", f"v{i}") for i in range(20000)]
        many_tags.append(("k00000", "merged_dup"))
        many_tags.append(("K19999", "merged_last"))
        many_flac = tmp / "many_tags.flac"
        many_takx = tmp / "many_tags.takx"
        write_flac_with_metadata(many_flac, pcm, many_tags, [])
        rm_enc = run_cmd([takc, "-e", "-x", "-p0", "--backend=native", "-overwrite", "-q", str(many_flac), str(many_takx)])
        check(rm_enc.returncode == 0 and many_takx.is_file(), "20,000-tag FLAC encodes to TAK-X cleanly", rm_enc.stderr.strip()[:160])
        rm_fi = run_cmd([takc, "-fi", str(many_takx)])
        check(
            rm_fi.returncode == 0
            and "K00000 = v0" in rm_fi.stdout
            and "K00000 = merged_dup" in rm_fi.stdout
            and "K19999 = v19999" in rm_fi.stdout
            and "K19999 = merged_last" in rm_fi.stdout,
            "-fi confirms case-insensitive merge across 20,000 distinct VorbisComment keys",
        )

        print("\n=== 9. Repeated tags exported to MP3 and M4A via FFmpeg ===")
        have_ffmpeg = shutil.which("ffmpeg") is not None
        have_lame = False
        if have_ffmpeg:
            enc_probe9 = run_cmd(["ffmpeg", "-hide_banner", "-encoders"])
            have_lame = "libmp3lame" in enc_probe9.stdout
        if ns.require_ffmpeg_export and not (have_ffmpeg and have_lame and has_mutagen):
            check(
                False,
                "FFmpeg export prerequisites available",
                f"ffmpeg={have_ffmpeg} libmp3lame={have_lame} mutagen={has_mutagen}",
            )
        elif have_ffmpeg and have_lame:
            exp_mp3 = tmp / "multi_tags.mp3"
            exp_alac = tmp / "multi_tags_alac.m4a"
            exp_aac = tmp / "multi_tags_aac.m4a"
            r_mp3 = run_cmd([takc, "-d", "-overwrite", "-q", str(mid_takx), str(exp_mp3)])
            r_alac = run_cmd([takc, "-d", "-overwrite", "-q", str(mid_takx), str(exp_alac)])
            r_aac = run_cmd([takc, "-d", "--bitrate=128k", "-overwrite", "-q", str(mid_takx), str(exp_aac)])
            check(
                r_mp3.returncode == 0 and exp_mp3.is_file() and exp_mp3.stat().st_size > 0,
                "repeated-tag TAK-X exports to MP3 with exit 0",
                r_mp3.stderr.strip()[:200],
            )
            check(
                r_alac.returncode == 0 and exp_alac.is_file() and exp_alac.stat().st_size > 0,
                "repeated-tag TAK-X exports to M4A (ALAC) with exit 0",
                r_alac.stderr.strip()[:200],
            )
            check(
                r_aac.returncode == 0 and exp_aac.is_file() and exp_aac.stat().st_size > 0,
                "repeated-tag TAK-X exports to M4A (AAC) with exit 0",
                r_aac.stderr.strip()[:200],
            )
            for label, fpath in (("MP3", exp_mp3), ("M4A ALAC", exp_alac), ("M4A AAC", exp_aac)):
                rv = run_cmd(["ffmpeg", "-nostdin", "-v", "error", "-i", str(fpath), "-f", "null", "-"])
                check(rv.returncode == 0 and not rv.stderr.strip(), f"FFmpeg decodes exported {label} cleanly", rv.stderr.strip()[:200])
            if has_mutagen:
                from mutagen.easyid3 import EasyID3
                from mutagen.mp3 import MP3
                from mutagen.mp4 import MP4

                mp3_t = MP3(str(exp_mp3))
                easy_t = EasyID3(str(exp_mp3))
                check(
                    list(mp3_t["TPE1"].text) == ["Alice", "Bob", "Charlène"],
                    "mutagen MP3 TPE1 preserves all three ARTIST values",
                    f"got={list(mp3_t['TPE1'].text) if 'TPE1' in mp3_t else None}",
                )
                check(
                    list(easy_t["artist"]) == ["Alice", "Bob", "Charlène"],
                    "mutagen EasyID3 artist preserves all three ARTIST values",
                    f"got={list(easy_t['artist']) if 'artist' in easy_t else None}",
                )
                check(
                    list(mp3_t["TCON"].text) == ["Jazz", "Fusion", "Live"],
                    "mutagen MP3 TCON preserves all three GENRE values",
                    f"got={list(mp3_t['TCON'].text) if 'TCON' in mp3_t else None}",
                )
                for label, fpath in (("M4A ALAC", exp_alac), ("M4A AAC", exp_aac)):
                    m4a_t = MP4(str(fpath))
                    got_art = list(m4a_t.get("\xa9ART", []))
                    got_gen = list(m4a_t.get("\xa9gen", []))
                    check(
                        got_art == ["Alice", "Bob", "Charlène"],
                        f"mutagen {label} ©ART preserves all three ARTIST values",
                        f"got={got_art}",
                    )
                    check(
                        got_gen == ["Jazz", "Fusion", "Live"],
                        f"mutagen {label} ©gen preserves all three GENRE values",
                        f"got={got_gen}",
                    )

                print("\n=== 10. Cover art pictures embedded in MP3 and M4A via FFmpeg ===")
                from mutagen.mp4 import MP4Cover

                front_sha = hashlib.sha256(front_png).hexdigest()
                back_sha = hashlib.sha256(back_jpg).hexdigest()

                mp3_apics = list(mp3_t.tags.getall("APIC")) if mp3_t.tags else []
                check(len(mp3_apics) == 2, f"mutagen MP3 reads both embedded APIC frames (got {len(mp3_apics)})")
                if len(mp3_apics) == 2:
                    by_type = {int(a.type): a for a in mp3_apics}
                    check(
                        3 in by_type
                        and hashlib.sha256(by_type[3].data).hexdigest() == front_sha
                        and by_type[3].mime == "image/png"
                        and by_type[3].desc == "Front Cover — 日本語",
                        "mutagen MP3 front PNG APIC matches SHA-256, MIME, type, and description",
                    )
                    check(
                        4 in by_type
                        and hashlib.sha256(by_type[4].data).hexdigest() == back_sha
                        and by_type[4].mime == "image/jpeg"
                        and by_type[4].desc == "Back",
                        "mutagen MP3 back JPEG APIC matches SHA-256, MIME, type, and description",
                    )

                for label, fpath in (("M4A ALAC", exp_alac), ("M4A AAC", exp_aac)):
                    m4a_t = MP4(str(fpath))
                    covrs = list(m4a_t.get("covr", []))
                    check(len(covrs) == 2, f"mutagen {label} reads both covr entries (got {len(covrs)})")
                    if len(covrs) == 2:
                        check(
                            hashlib.sha256(bytes(covrs[0])).hexdigest() == front_sha
                            and covrs[0].imageformat == MP4Cover.FORMAT_PNG,
                            f"mutagen {label} front PNG covr matches SHA-256 and FORMAT_PNG",
                        )
                        check(
                            hashlib.sha256(bytes(covrs[1])).hexdigest() == back_sha
                            and covrs[1].imageformat == MP4Cover.FORMAT_JPEG,
                            f"mutagen {label} back JPEG covr matches SHA-256 and FORMAT_JPEG",
                        )

                # Picture-only FLAC (zero text tags, single PNG cover) -> TAK-X -> MP3 & M4A
                pic_only_flac = tmp / "pic_only.flac"
                pic_only_takx = tmp / "pic_only.takx"
                pic_only_mp3 = tmp / "pic_only.mp3"
                pic_only_m4a = tmp / "pic_only.m4a"
                write_flac_with_metadata(pic_only_flac, pcm, [], [pic_front_raw])
                rp_e = run_cmd([takc, "-e", "-x", "-p0", "--backend=native", "-overwrite", "-q", str(pic_only_flac), str(pic_only_takx)])
                rp_m = run_cmd([takc, "-d", "-overwrite", "-q", str(pic_only_takx), str(pic_only_mp3)])
                rp_a = run_cmd([takc, "-d", "-overwrite", "-q", str(pic_only_takx), str(pic_only_m4a)])
                check(
                    rp_e.returncode == 0 and rp_m.returncode == 0 and rp_a.returncode == 0,
                    "picture-only FLAC -> TAK-X -> MP3 and M4A exits 0",
                    (rp_e.stderr + rp_m.stderr + rp_a.stderr).strip()[:200],
                )
                po_mp3_apics = list(MP3(str(pic_only_mp3)).tags.getall("APIC")) if MP3(str(pic_only_mp3)).tags else []
                check(
                    len(po_mp3_apics) == 1 and hashlib.sha256(po_mp3_apics[0].data).hexdigest() == front_sha,
                    "mutagen reads picture-only MP3 APIC with exact SHA-256",
                )
                po_m4a_covrs = list(MP4(str(pic_only_m4a)).get("covr", []))
                check(
                    len(po_m4a_covrs) == 1
                    and hashlib.sha256(bytes(po_m4a_covrs[0])).hexdigest() == front_sha
                    and po_m4a_covrs[0].imageformat == MP4Cover.FORMAT_PNG,
                    "mutagen reads picture-only M4A covr with exact SHA-256",
                )

                # M4A takes no GIF: takc says so instead of dropping it silently. MP3 keeps it.
                gif = b"GIF89a" + bytes(20)
                gif_flac = tmp / "gif.flac"
                write_flac_with_metadata(gif_flac, pcm, [("TITLE", "Gif")], [build_picture_block(3, "image/png", "", 1, 1, 8, 0, gif)])
                gif_takx = tmp / "gif.takx"
                rg_e = run_cmd([takc, "-e", "-x", "-p0", "--backend=native", "-overwrite", "-q", str(gif_flac), str(gif_takx)])
                rg_a = run_cmd([takc, "-d", "-overwrite", "-q", str(gif_takx), str(tmp / "gif.m4a")])
                rg_m = run_cmd([takc, "-d", "-overwrite", "-q", str(gif_takx), str(tmp / "gif.mp3")])
                check(
                    rg_e.returncode == 0 and rg_a.returncode == 0 and "1 embedded picture(s) not written" in rg_a.stderr,
                    "a GIF cover is reported when an M4A cannot hold it",
                    rg_a.stderr.strip()[:200],
                )
                gif_apics = list(MP3(str(tmp / "gif.mp3")).tags.getall("APIC"))
                check(
                    rg_m.returncode == 0 and "not written" not in rg_m.stderr and [a.data for a in gif_apics] == [gif],
                    "an MP3 keeps the GIF cover",
                    rg_m.stderr.strip()[:200],
                )
            else:
                print("  [SKIP] mutagen not installed for FFmpeg MP3/M4A tag assertions")
        else:
            print("  [SKIP] ffmpeg or libmp3lame not available")

        print("\n=== 11. Repeated tags do not load the exported audio into memory ===")
        if hasattr(os, "wait4"):
            # A stand-in for FFmpeg writes a 256 MiB file, so that the audio is far larger than takc's own needs.
            audio_mib = 256
            fake_dir = tmp / "fake_ffmpeg"
            fake_dir.mkdir()
            fake = fake_dir / "ffmpeg"
            fake.write_text(FAKE_FFMPEG.format(python=sys.executable, audio_bytes=audio_mib << 20), encoding="utf-8")
            fake.chmod(0o755)
            for ext, marker in (("mp3", b"Alice\0Bob"), ("m4a", b"Bob")):
                out = tmp / f"large_export.{ext}"
                proc = subprocess.Popen(
                    [takc, "-d", "-overwrite", "-q", str(mid_takx), str(out)],
                    env={**os.environ, "PATH": str(fake_dir)},
                    stderr=subprocess.PIPE,
                )
                err = proc.stderr.read().decode("utf-8", "replace")
                proc.stderr.close()
                _, status, usage = os.wait4(proc.pid, 0)
                proc.returncode = os.waitstatus_to_exitcode(status)
                peak_mib = usage.ru_maxrss / (1 << 20 if sys.platform == "darwin" else 1 << 10)
                head_tail = b""
                if out.is_file():
                    with open(out, "rb") as fh:
                        head_tail = fh.read(4096)
                        fh.seek(-4096, os.SEEK_END)
                        head_tail += fh.read()
                check(
                    proc.returncode == 0 and marker in head_tail and out.stat().st_size >= audio_mib << 20,
                    f"repeated tags are written to a {audio_mib} MiB {ext.upper()} export",
                    err.strip()[:200],
                )
                check(
                    peak_mib < audio_mib,
                    f"exporting it to {ext.upper()} needs less memory than the audio's size",
                    f"peak={peak_mib:.0f} MiB",
                )
                out.unlink(missing_ok=True)
        else:
            print("  [SKIP] this system does not report a child process's peak memory")

    print(f"\nSummary: {passed} passed, {failed} failed")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
