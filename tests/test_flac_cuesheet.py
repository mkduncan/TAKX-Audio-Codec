# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""End-to-end verification that FLAC CUESHEET metadata blocks (type 5) round-trip
through TAK-X losslessly and match metaflac verbatim when available."""

import argparse
import base64
import hashlib
import math
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import wave

ROOT = Path(__file__).resolve().parent.parent


def run_cmd(cmd: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, capture_output=True, text=True, check=False)


def make_pcm16_stereo(frames: int, sample_rate: int = 44100) -> bytes:
    out = bytearray(frames * 4)
    for i in range(frames):
        t = i / sample_rate
        l_val = int(12000.0 * math.sin(2.0 * math.pi * 440.0 * t))
        r_val = int(12000.0 * math.sin(2.0 * math.pi * 660.0 * t))
        struct.pack_into("<hh", out, i * 4, l_val, r_val)
    return bytes(out)


def write_wav_16s(path: Path, pcm: bytes, sample_rate: int = 44100) -> None:
    with wave.open(str(path), "wb") as wf:
        wf.setnchannels(2)
        wf.setsampwidth(2)
        wf.setframerate(sample_rate)
        wf.writeframes(pcm)


def read_wav_pcm(path: Path) -> bytes:
    with wave.open(str(path), "rb") as wf:
        return wf.readframes(wf.getnframes())


def make_minimal_png(width: int = 2, height: int = 2) -> bytes:
    import zlib

    def chunk(ctype: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + ctype + data + struct.pack(">I", zlib.crc32(ctype + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    raw = b"".join(b"\x00" + b"\x40\x80\xc0" * width for _ in range(height))
    idat = zlib.compress(raw)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")


def build_picture_block(pic_type: int, mime: str, desc: str, w: int, h: int, depth: int, colors: int, data: bytes) -> bytes:
    mb = mime.encode("ascii")
    db = desc.encode("utf-8")
    return (
        struct.pack(">II", pic_type, len(mb))
        + mb
        + struct.pack(">I", len(db))
        + db
        + struct.pack(">IIIII", w, h, depth, colors, len(data))
        + data
    )


def build_cuesheet_block(total_samples: int) -> bytes:
    def make_track(offset: int, num: int, isrc: bytes, flags: int, indices: list[tuple[int, int]]) -> bytes:
        t = bytearray()
        t += struct.pack(">Q", offset)
        t.append(num)
        t += isrc.ljust(12, b"\x00")[:12]
        t.append(flags)
        t += b"\x00" * 13
        t.append(len(indices))
        for ioff, inum in indices:
            t += struct.pack(">Q", ioff)
            t.append(inum)
            t += b"\x00" * 3
        return bytes(t)

    b = bytearray()
    b += b"1234567890123".ljust(128, b"\x00")
    b += struct.pack(">Q", 88200)
    b.append(0x80)  # is_cd = 1
    b += b"\x00" * 258
    b.append(3)  # track 1, track 2, lead-out (170)
    b += make_track(0, 1, b"USRC17607839", 0x00, [(0, 0), (588, 1)])
    b += make_track(88200, 2, b"", 0x40, [(0, 1)])  # pre-emphasis flag
    b += make_track(total_samples, 170, b"", 0x00, [])
    return bytes(b)


def write_flac_with_blocks(path: Path, pcm: bytes, tags: list[tuple[str, str]], cuesheets: list[bytes], pictures: list[bytes]) -> None:
    """Create a valid uncompressed VERBATIM FLAC file containing the given metadata blocks."""
    sample_rate = 44100
    channels = 2
    bps = 16
    total_samples = len(pcm) // 4
    block_size = 4096

    md5_hex = hashlib.md5(pcm).digest()
    si_x = ((sample_rate & 0xFFFFF) << 44) | (((channels - 1) & 0x7) << 41) | (((bps - 1) & 0x1F) << 36) | (total_samples & 0xFFFFFFFFF)
    streaminfo = struct.pack(">HH", block_size, block_size) + b"\x00" * 6 + struct.pack(">Q", si_x) + md5_hex

    extra: list[tuple[int, bytes]] = []
    if tags:
        vendor = b"takc-test"
        vc = bytearray(struct.pack("<I", len(vendor)) + vendor + struct.pack("<I", len(tags)))
        for k, v in tags:
            entry = f"{k}={v}".encode("utf-8")
            vc += struct.pack("<I", len(entry)) + entry
        extra.append((4, bytes(vc)))
    for cue in cuesheets:
        extra.append((5, cue))
    for pic in pictures:
        extra.append((6, pic))

    out = bytearray(b"fLaC")
    out.append(0x80 if not extra else 0x00)
    out += len(streaminfo).to_bytes(3, "big") + streaminfo
    for idx, (btype, payload) in enumerate(extra):
        is_last = idx + 1 == len(extra)
        out.append((0x80 if is_last else 0x00) | (btype & 0x7F))
        out += len(payload).to_bytes(3, "big") + payload

    def crc8(data: bytes) -> int:
        c = 0
        for byte in data:
            c ^= byte
            for _ in range(8):
                c = ((c << 1) ^ 0x07) & 0xFF if (c & 0x80) else (c << 1) & 0xFF
        return c

    def crc16(data: bytes) -> int:
        c = 0
        for byte in data:
            c ^= byte << 8
            for _ in range(8):
                c = ((c << 1) ^ 0x8005) & 0xFFFF if (c & 0x8000) else (c << 1) & 0xFFFF
        return c

    def utf8_u64(v: int) -> bytes:
        if v < 0x80:
            return bytes([v])
        if v < 0x800:
            return bytes([0xC0 | (v >> 6), 0x80 | (v & 0x3F)])
        if v < 0x10000:
            return bytes([0xE0 | (v >> 12), 0x80 | ((v >> 6) & 0x3F), 0x80 | (v & 0x3F)])
        return bytes([0xF0 | (v >> 18), 0x80 | ((v >> 12) & 0x3F), 0x80 | ((v >> 6) & 0x3F), 0x80 | (v & 0x3F)])

    pos = 0
    frame_no = 0
    while pos < total_samples:
        bs = min(block_size, total_samples - pos)
        if bs == 4096:
            bs_code, bs_extra = 12, b""
        else:
            bs_code, bs_extra = 7, struct.pack(">H", bs - 1)
        fhdr = bytearray([0xFF, 0xF8, (bs_code << 4) | 0x09, 0x18])
        fhdr += utf8_u64(frame_no) + bs_extra
        fhdr.append(crc8(bytes(fhdr)))
        fbuf = bytearray(fhdr)
        for ch in range(channels):
            fbuf.append(0x02)  # VERBATIM subframe
            for i in range(bs):
                sample_off = ((pos + i) * channels + ch) * 2
                s = struct.unpack_from("<h", pcm, sample_off)[0]
                fbuf += struct.pack(">h", s)
        fbuf += struct.pack(">H", crc16(bytes(fbuf)))
        out += fbuf
        pos += bs
        frame_no += 1

    path.write_bytes(bytes(out))


def extract_flac_blocks(path: Path) -> tuple[list[tuple[str, str]], list[bytes], list[bytes]]:
    raw = path.read_bytes()
    assert raw[:4] == b"fLaC", "missing fLaC marker"
    off = 4
    tags: list[tuple[str, str]] = []
    cues: list[bytes] = []
    pics: list[bytes] = []
    is_last = False
    while not is_last:
        mh = raw[off]
        is_last = (mh & 0x80) != 0
        btype = mh & 0x7F
        blen = int.from_bytes(raw[off + 1 : off + 4], "big")
        payload = raw[off + 4 : off + 4 + blen]
        off += 4 + blen
        if btype == 4:
            vlen = struct.unpack_from("<I", payload, 0)[0]
            p = 4 + vlen
            cnt = struct.unpack_from("<I", payload, p)[0]
            p += 4
            for _ in range(cnt):
                clen = struct.unpack_from("<I", payload, p)[0]
                p += 4
                kv = payload[p : p + clen].decode("utf-8")
                p += clen
                k, v = kv.split("=", 1)
                tags.append((k, v))
        elif btype == 5:
            cues.append(payload)
        elif btype == 6:
            pics.append(payload)
    return tags, cues, pics


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--takc", default=os.environ.get("TAKC_BIN", ""))
    ap.add_argument("--require-metaflac", action="store_true")
    ns = ap.parse_args()

    takc = ns.takc
    if not takc:
        cand = ROOT / "build" / "bin" / ("takc.exe" if os.name == "nt" else "takc")
        takc = str(cand)
    if not os.path.exists(takc):
        print(f"[FAIL] takc binary not found: {takc!r}")
        return 1

    has_metaflac = shutil.which("metaflac") is not None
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

    with tempfile.TemporaryDirectory(prefix="takx_cue_") as tmp_str:
        tmp = Path(tmp_str)
        total_samples = 176400  # 4.0 s @ 44.1 kHz = exact 300 CDDA frames
        pcm = make_pcm16_stereo(total_samples, 44100)
        pcm_sha = hashlib.sha256(pcm).hexdigest()
        cue_raw = build_cuesheet_block(total_samples)
        cue_b64 = base64.b64encode(cue_raw).decode("ascii")
        png = make_minimal_png(2, 2)
        pic_raw = build_picture_block(3, "image/png", "Front", 2, 2, 24, 0, png)

        src_tags = [
            ("TITLE", "Cue Round Trip"),
            ("ARTIST", "Single Artist"),
            ("CUESHEET", "REM COMMENT text tag"),
        ]
        src_flac = tmp / "src.flac"
        mid_takx = tmp / "mid.takx"
        out_flac = tmp / "out.flac"
        rt_takx = tmp / "rt.takx"
        rt_wav = tmp / "rt.wav"
        write_flac_with_blocks(src_flac, pcm, src_tags, [cue_raw], [pic_raw])

        print("=== 1. FLAC CUESHEET -> TAK-X -> FLAC round-trip ===")
        re1 = run_cmd([takc, "-e", "-x", "-p0", "--backend=native", "-overwrite", "-q", str(src_flac), str(mid_takx)])
        rd1 = run_cmd([takc, "-d", "-overwrite", "-q", str(mid_takx), str(out_flac)])
        check(re1.returncode == 0 and mid_takx.is_file(), "FLAC with CUESHEET encodes to TAK-X", re1.stderr.strip()[:160])
        check(rd1.returncode == 0 and out_flac.is_file(), "TAK-X decodes back to FLAC", rd1.stderr.strip()[:160])

        re2 = run_cmd([takc, "-e", "-x", "-p0", "--backend=native", "-overwrite", "-q", str(out_flac), str(rt_takx)])
        rd2 = run_cmd([takc, "-d", "-overwrite", "-q", str(rt_takx), str(rt_wav)])
        check(
            re2.returncode == 0 and rd2.returncode == 0 and hashlib.sha256(read_wav_pcm(rt_wav)).hexdigest() == pcm_sha,
            "round-tripped FLAC preserves exact PCM SHA-256",
        )

        out_tags, out_cues, out_pics = extract_flac_blocks(out_flac)
        check(len(out_cues) == 1 and out_cues[0] == cue_raw, "FLAC btype=5 CUESHEET payload is byte-identical after round-trip")
        check(out_pics == [pic_raw], "FLAC btype=6 PICTURE payload preserved alongside CUESHEET")
        tag_dict: dict[str, list[str]] = {}
        for k, v in out_tags:
            tag_dict.setdefault(k.upper(), []).append(v)
        check(
            tag_dict.get("TITLE") == ["Cue Round Trip"]
            and tag_dict.get("ARTIST") == ["Single Artist"]
            and tag_dict.get("CUESHEET") == ["REM COMMENT text tag"]
            and "METADATA_BLOCK_CUESHEET" not in tag_dict,
            "Vorbis comments (including text CUESHEET) survive with no collision",
            f"got={tag_dict}",
        )

        print("\n=== 2. -fi formatting ===")
        for label, target in (("TAK-X", mid_takx), ("FLAC", out_flac)):
            rfi = run_cmd([takc, "-fi", str(target)])
            check(rfi.returncode == 0, f"-fi succeeds on {label}")
            check(
                "METADATA_BLOCK_CUESHEET = <embedded cuesheet:" in rfi.stdout and cue_b64 not in rfi.stdout,
                f"-fi summarizes CUESHEET without dumping raw base64 on {label}",
            )

        print("\n=== 3. Multi-valued ARTIST + binary CUESHEET round-trip ===")
        mv_flac = tmp / "mv.flac"
        mv_takx = tmp / "mv.takx"
        mv_out = tmp / "mv_out.flac"
        write_flac_with_blocks(
            mv_flac,
            pcm,
            [("ARTIST", "Alice"), ("ARTIST", "Bob"), ("TITLE", "Multi Cue")],
            [cue_raw],
            [],
        )
        rm1 = run_cmd([takc, "-e", "-x", "-p0", "--backend=native", "-overwrite", "-q", str(mv_flac), str(mv_takx)])
        rm2 = run_cmd([takc, "-d", "-overwrite", "-q", str(mv_takx), str(mv_out)])
        check(rm1.returncode == 0 and rm2.returncode == 0, "multi-valued ARTIST + CUESHEET round-trip succeeds")
        mv_tags, mv_cues, _ = extract_flac_blocks(mv_out)
        mv_dict: dict[str, list[str]] = {}
        for k, v in mv_tags:
            mv_dict.setdefault(k.upper(), []).append(v)
        check(
            mv_cues == [cue_raw] and mv_dict.get("ARTIST") == ["Alice", "Bob"],
            "multi-valued ARTIST and binary CUESHEET both survive",
            f"tags={mv_dict}",
        )

        print("\n=== 4. Malformed CUESHEET block does not crash decoding ===")
        bad_flac = tmp / "bad_cue.flac"
        bad_takx = tmp / "bad_cue.takx"
        write_flac_with_blocks(bad_flac, pcm, [("TITLE", "Bad Cue")], [b"\x01\x02\x03trunc"], [])
        rb = run_cmd([takc, "-e", "-x", "-p0", "--backend=native", "-overwrite", "-q", str(bad_flac), str(bad_takx)])
        check(rb.returncode == 0 and bad_takx.is_file(), "malformed CUESHEET block skipped safely without crash", rb.stderr.strip()[:160])

        print("\n=== 4b. A part cut out with --seek does not keep the cue sheet ===")
        cut_flac = tmp / "cut.flac"
        cut_tak = tmp / "cut.tak"
        cut_tak_flac = tmp / "cut_tak.flac"
        rc1 = run_cmd([takc, "-d", "--seek=1.0s:2.0s", "-overwrite", "-q", str(mid_takx), str(cut_flac)])
        rc2 = run_cmd([takc, "-e", "-tak", "--seek=1.0s:2.0s", "-overwrite", "-q", str(mid_takx), str(cut_tak)])
        rc3 = run_cmd([takc, "-d", "-overwrite", "-q", str(cut_tak), str(cut_tak_flac)])
        check(rc1.returncode == 0, "--seek to FLAC succeeds", rc1.stderr.strip()[:160])
        check(rc2.returncode == 0 and rc3.returncode == 0, "--seek from TAK-X to TAK succeeds", (rc2.stderr + rc3.stderr).strip()[:160])
        for label, cut in (("FLAC", cut_flac), ("TAK", cut_tak_flac)):
            if not cut.is_file():
                continue
            cut_tags, cut_cues, _ = extract_flac_blocks(cut)
            names = {k.upper() for k, _ in cut_tags}
            check(
                not cut_cues and "CUESHEET" not in names and "METADATA_BLOCK_CUESHEET" not in names and "TITLE" in names,
                f"the cut {label} keeps its other tags and has no cue sheet",
                f"tags={sorted(names)} cues={len(cut_cues)}",
            )

        print("\n=== 5. FFmpeg MP3 export skips base64 cuesheet blob ===")
        if shutil.which("ffmpeg") is not None:
            enc_probe = run_cmd(["ffmpeg", "-hide_banner", "-encoders"])
            if "libmp3lame" in enc_probe.stdout:
                out_mp3 = tmp / "cue_export.mp3"
                rf = run_cmd([takc, "-d", "-overwrite", "-q", str(mid_takx), str(out_mp3)])
                check(
                    rf.returncode == 0 and out_mp3.is_file() and out_mp3.stat().st_size > 0,
                    "single-valued tag + CUESHEET TAK-X exports to MP3 with exit 0",
                    rf.stderr.strip()[:200],
                )
                rv = run_cmd(["ffmpeg", "-nostdin", "-v", "error", "-i", str(out_mp3), "-f", "null", "-"])
                check(rv.returncode == 0 and not rv.stderr.strip(), "FFmpeg decodes exported MP3 cleanly")
            else:
                print("  [SKIP] ffmpeg missing libmp3lame encoder")
        else:
            print("  [SKIP] ffmpeg not installed")

        print("\n=== 6. metaflac cuesheet import/export verbatim parity ===")
        if ns.require_metaflac and not has_metaflac:
            check(False, "metaflac available (--require-metaflac)")
        elif has_metaflac:
            mf_flac = tmp / "mf_src.flac"
            mf_takx = tmp / "mf_mid.takx"
            mf_out = tmp / "mf_out.flac"
            cue_file = tmp / "album.cue"
            write_flac_with_blocks(mf_flac, pcm, [("TITLE", "Metaflac Cue")], [], [])
            cue_file.write_text(
                'CATALOG 1234567890123\n'
                'FILE "mf_src.flac" WAVE\n'
                '  TRACK 01 AUDIO\n'
                '    ISRC USRC17607839\n'
                '    INDEX 00 00:00:00\n'
                '    INDEX 01 00:00:01\n'
                '  TRACK 02 AUDIO\n'
                '    INDEX 01 00:02:00\n',
                encoding="utf-8",
            )
            ri = run_cmd(["metaflac", f"--import-cuesheet-from={cue_file}", str(mf_flac)])
            check(ri.returncode == 0, "metaflac imports .cue sheet into source FLAC", ri.stderr.strip()[:160])
            re_m = run_cmd([takc, "-e", "-x", "-p0", "--backend=native", "-overwrite", "-q", str(mf_flac), str(mf_takx)])
            rd_m = run_cmd([takc, "-d", "-overwrite", "-q", str(mf_takx), str(mf_out)])
            check(re_m.returncode == 0 and rd_m.returncode == 0, "metaflac-imported FLAC round-trips through TAK-X")
            ex_src = run_cmd(["metaflac", "--export-cuesheet-to=-", str(mf_flac)])
            ex_out = run_cmd(["metaflac", "--export-cuesheet-to=-", str(mf_out)])
            # metaflac names the file it reads in the FILE line.
            out_cue = ex_out.stdout.replace(mf_out.name, mf_flac.name)
            check(
                ex_src.returncode == 0 and ex_out.returncode == 0 and ex_src.stdout == out_cue,
                "metaflac --export-cuesheet-to=- is the same after the round-trip, except for the file name",
                f"source={ex_src.stdout!r} result={ex_out.stdout!r}",
            )
        else:
            print("  [SKIP] metaflac not installed")

    print(f"\nSummary: {passed} passed, {failed} failed")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
