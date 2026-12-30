#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Extended TAK 2.3.3 compatibility, seeking, threading, preset, and CLI option tests.

Covers:
  - App3-E2: TAK 2.3.3 --seek=A:B with -st (TKST seek table) and without -st (sync search),
             inside first frame, across frames, at end, plus hybrid .tak + .takc seek.
  - App3-E4: TAK 2.3.3 multi-threaded encoder (-tn1/-tn4/-tn8) and decoder (-tn1/-tn8)
             byte-for-byte determinism.
  - App3-E6: All presets -p0..-p4m, -pMax, -p5 in both TAK 2.3.3 and TAK-X modes
             (plus Reference Takc.exe verification when TAKC_EXE is available).
  - App3-E7: CLI options --in-format, -fsl#, -wm46, -c=path & -noc on .tak,
             .takx -> .tak tag propagation, 8-bit & 32-bit containers, and .ape/.shn probe.

Usage:
    python tests/test_tak_compat_extended.py --takc build/bin/takc.exe
"""

from __future__ import annotations

import argparse
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

for _stream in (sys.stdout, sys.stderr):
    if hasattr(_stream, "reconfigure"):
        _stream.reconfigure(encoding="utf-8", errors="replace")

ROOT = Path(__file__).resolve().parent.parent


def resolve_takc(explicit: str | None) -> Path:
    candidates: list[Path] = []
    if explicit:
        candidates.append(Path(explicit))
    if os.environ.get("TAKC_BIN"):
        candidates.append(Path(os.environ["TAKC_BIN"]))
    for rel in ("build/bin/takc.exe", "build/bin/Release/takc.exe", "build/bin/takc", "takc.exe", "takc"):
        candidates.append(ROOT / rel)
    for p in candidates:
        if p.is_file():
            return p.resolve()
    raise FileNotFoundError("Could not find takc binary; pass --takc or set TAKC_BIN")


def resolve_ref_takc() -> Path | None:
    for cand in (os.environ.get("TAKC_EXE"), str(ROOT / "Reference" / "Applications" / "Takc.exe")):
        if cand and Path(cand).is_file():
            return Path(cand).resolve()
    return None


def write_wav(path: Path, pcm: bytes, sr: int, ch: int, bps: int) -> None:
    ba = ch * (bps // 8)
    br = sr * ba
    dlen = len(pcm)
    pad = b"\x00" if (dlen & 1) else b""
    riff_sz = 4 + 24 + 8 + dlen + len(pad)
    hdr = struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF",
        riff_sz,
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
        dlen,
    )
    path.write_bytes(hdr + pcm + pad)


def read_wav_pcm(path: Path) -> bytes:
    raw = path.read_bytes()
    pos = 12
    while pos + 8 <= len(raw):
        cid = raw[pos : pos + 4]
        csz = struct.unpack_from("<I", raw, pos + 4)[0]
        pos += 8
        if cid == b"data":
            return raw[pos : pos + csz]
        pos += csz + (csz & 1)
    raise ValueError(f"No data chunk in {path}")


def make_stereo16_pcm(n_samples: int, sr: int = 44100) -> bytes:
    out = bytearray()
    st = 0x51525354
    for i in range(n_samples):
        st = (st * 1103515245 + 12345) & 0x7FFFFFFF
        n1 = ((st >> 16) & 511) - 256
        st = (st * 1103515245 + 12345) & 0x7FFFFFFF
        n2 = ((st >> 16) & 511) - 256
        t = 2.0 * math.pi * i / sr
        env = 0.65 + 0.30 * math.sin(2.0 * math.pi * 1.5 * i / sr)
        base = env * (14000.0 * math.sin(370.0 * t) + 5200.0 * math.sin(1110.0 * t + 0.3) + 2100.0 * math.cos(2900.0 * t))
        lv = max(-32768, min(32767, int(base + n1)))
        rv = max(-32768, min(32767, int(0.82 * base - 3100.0 * math.sin(740.0 * t) + n2)))
        out += struct.pack("<hh", lv, rv)
    return bytes(out)


def run_cmd(cmd: list[str], env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env, timeout=120)


def main() -> int:
    parser = argparse.ArgumentParser(description="Extended TAK 2.3.3 compatibility and CLI option test suite.")
    parser.add_argument("--takc", help="Path to takc binary.")
    args = parser.parse_args()

    takc = str(resolve_takc(args.takc))
    ref_takc = resolve_ref_takc()
    has_ffmpeg = shutil.which("ffmpeg") is not None

    passed = 0
    failed = 0
    skipped = 0

    def check(cond: bool, label: str, detail: str = "") -> None:
        nonlocal passed, failed
        if cond:
            passed += 1
            print(f"  [PASS] {label}" + (f" ({detail})" if detail else ""))
        else:
            failed += 1
            print(f"  [FAIL] {label}" + (f" ({detail})" if detail else ""))

    def skip(label: str, reason: str) -> None:
        nonlocal skipped
        skipped += 1
        print(f"  [SKIP] {label} ({reason})")

    with tempfile.TemporaryDirectory(prefix="takx_compat_ext_") as tmp_s:
        tmp = Path(tmp_s)

        # Multi-frame 30,000-sample stereo WAV (~3 TAK frames of 11,025 samples)
        pcm_multi = make_stereo16_pcm(30000, 44100)
        w_multi = tmp / "multi30k.wav"
        write_wav(w_multi, pcm_multi, 44100, 2, 16)

        # Compact 2,048-sample stereo WAV for exhaustive preset sweep
        pcm_short = make_stereo16_pcm(2048, 44100)
        w_short = tmp / "short2k.wav"
        write_wav(w_short, pcm_short, 44100, 2, 16)

        # === 1. App3-E2: TAK 2.3.3 --seek=A:B (with -st, without -st, and hybrid .tak+.takc) ===
        print("\n=== 1. TAK 2.3.3 Seeking (-st seek table, sync search, hybrid .tak+.takc) ===")
        tak_st = tmp / "seek_st.tak"
        tak_nost = tmp / "seek_nost.tak"
        r_st = run_cmd([takc, "-e", "-tak", "-p1", "-st", "-md5", "-overwrite", "-q", str(w_multi), str(tak_st)])
        r_nost = run_cmd([takc, "-e", "-tak", "-p1", "-md5", "-overwrite", "-q", str(w_multi), str(tak_nost)])
        check(r_st.returncode == 0 and r_nost.returncode == 0, "Encode multi-frame .tak with and without -st")

        for mode_label, src_tak in [("with -st (TKST table)", tak_st), ("without -st (sync search)", tak_nost)]:
            for rng_label, a, b in [
                ("inside first frame", 100, 2500),
                ("across frame boundaries", 9000, 22000),
                ("at stream end", 25000, 30000),
            ]:
                out_w = tmp / f"seek_{src_tak.stem}_{a}_{b}.wav"
                rs = run_cmd([takc, "-d", f"--seek={a}:{b}", "-overwrite", "-q", str(src_tak), str(out_w)])
                ok = rs.returncode == 0 and out_w.is_file() and read_wav_pcm(out_w) == pcm_multi[a * 4 : b * 4]
                check(ok, f"TAK 2.3.3 --seek={a}:{b} ({rng_label}, {mode_label})")

        # App3-E2: multi-entry TKST seek table (8 frames via -fsl4096 -> TKST stores frames 0 and 4)
        tak_st_many = tmp / "seek_st_many.tak"
        r_st_many = run_cmd([takc, "-e", "-tak", "-p1", "-fsl4096", "-st", "-md5", "-overwrite", "-q", str(w_multi), str(tak_st_many)])
        out_st_many = tmp / "seek_st_many_dec.wav"
        r_st_seek = run_cmd([takc, "-d", "--seek=20000:28000", "-overwrite", "-q", str(tak_st_many), str(out_st_many)])
        check(
            r_st_many.returncode == 0
            and r_st_seek.returncode == 0
            and out_st_many.is_file()
            and read_wav_pcm(out_st_many) == pcm_multi[20000 * 4 : 28000 * 4],
            "TAK 2.3.3 -fsl4096 -st --seek=20000:28000 resolves non-zero TKST entry",
        )

        # Hybrid .tak + .takc seek
        tak_hyb = tmp / "seek_hyb.tak"
        takc_custom = tmp / "custom_sidecar.takc"
        r_hyb = run_cmd(
            [takc, "-e", "-tak", "-p1", "-st", "-lossy2", f"-c={takc_custom}", "-overwrite", "-q", str(w_multi), str(tak_hyb)]
        )
        check(r_hyb.returncode == 0 and tak_hyb.is_file() and takc_custom.is_file(), "Encode hybrid .tak + explicit -c=path .takc")

        out_hyb_ll = tmp / "seek_hyb_ll.wav"
        out_hyb_lossy = tmp / "seek_hyb_lossy.wav"
        r_hl = run_cmd([takc, "-d", f"-c={takc_custom}", "--seek=9000:22000", "-overwrite", "-q", str(tak_hyb), str(out_hyb_ll)])
        r_hlo = run_cmd([takc, "-d", "-noc", "--seek=9000:22000", "-overwrite", "-q", str(tak_hyb), str(out_hyb_lossy)])
        ll_pcm = read_wav_pcm(out_hyb_ll) if r_hl.returncode == 0 and out_hyb_ll.is_file() else b""
        lo_pcm = read_wav_pcm(out_hyb_lossy) if r_hlo.returncode == 0 and out_hyb_lossy.is_file() else b""
        exp_slice = pcm_multi[9000 * 4 : 22000 * 4]
        check(r_hl.returncode == 0 and ll_pcm == exp_slice, "Hybrid .tak + -c=path --seek=9000:22000 lossless exact")
        check(
            r_hlo.returncode == 0 and len(lo_pcm) == len(exp_slice) and lo_pcm != exp_slice,
            "Hybrid .tak -noc --seek=9000:22000 standalone lossy (differs from lossless)",
        )

        # === 2. App3-E4: TAK 2.3.3 thread determinism ===
        print("\n=== 2. TAK 2.3.3 Thread Determinism (-tn1 / -tn4 / -tn8) ===")
        t1 = tmp / "det_tn1.tak"
        t4 = tmp / "det_tn4.tak"
        t8 = tmp / "det_tn8.tak"
        re1 = run_cmd([takc, "-e", "-tak", "-p2", "-md5", "-tn1", "-overwrite", "-q", str(w_multi), str(t1)])
        re4 = run_cmd([takc, "-e", "-tak", "-p2", "-md5", "-tn4", "-overwrite", "-q", str(w_multi), str(t4)])
        re8 = run_cmd([takc, "-e", "-tak", "-p2", "-md5", "-tn8", "-overwrite", "-q", str(w_multi), str(t8)])
        check(
            re1.returncode == 0 and re4.returncode == 0 and re8.returncode == 0
            and t1.read_bytes() == t4.read_bytes() and t1.read_bytes() == t8.read_bytes(),
            "TAK 2.3.3 encode byte-identical across -tn1, -tn4, -tn8",
        )
        d1 = tmp / "det_dec_tn1.wav"
        d8 = tmp / "det_dec_tn8.wav"
        rd1 = run_cmd([takc, "-d", "-md5", "-tn1", "-overwrite", "-q", str(t1), str(d1)])
        rd8 = run_cmd([takc, "-d", "-md5", "-tn8", "-overwrite", "-q", str(t1), str(d8)])
        check(
            rd1.returncode == 0 and rd8.returncode == 0
            and d1.read_bytes() == d8.read_bytes() and read_wav_pcm(d1) == pcm_multi,
            "TAK 2.3.3 decode byte-identical across -tn1 and -tn8",
        )

        # === 3. App3-E6: All presets -p0..-p4m, -pMax, -p5 ===
        print("\n=== 3. Preset Sweep (-p0..-p4m, -pMax, -p5) ===")
        presets = [
            "p0", "p0e", "p0m",
            "p1", "p1e", "p1m",
            "p2", "p2e", "p2m",
            "p3", "p3e", "p3m",
            "p4", "p4e", "p4m",
            "pMax", "p5",
        ]
        ref_prefix = ([str(ref_takc)] if os.name == "nt" else ["wine", str(ref_takc)]) if ref_takc else None
        ref_env = {**os.environ, "WINEDEBUG": "-all"}
        if not ref_prefix:
            skip("Reference Takc.exe preset decode cross-check (all 17 presets)", "Reference Takc.exe not found")

        for pr in presets:
            t_out = tmp / f"pr_{pr}.tak"
            t_dec = tmp / f"pr_{pr}_tak.wav"
            rt_e = run_cmd([takc, "-e", "-tak", f"-{pr}", "-md5", "-overwrite", "-q", str(w_short), str(t_out)])
            rt_d = run_cmd([takc, "-d", "-md5", "-overwrite", "-q", str(t_out), str(t_dec)])
            check(
                rt_e.returncode == 0 and rt_d.returncode == 0 and read_wav_pcm(t_dec) == pcm_short,
                f"TAK 2.3.3 -{pr} roundtrip",
            )
            if ref_prefix:
                ref_w = tmp / f"pr_{pr}_ref.wav"
                rr = run_cmd(ref_prefix + ["-d", "-overwrite", "-silent", str(t_out), str(ref_w)], env=ref_env)
                check(
                    rr.returncode == 0 and ref_w.is_file() and read_wav_pcm(ref_w) == pcm_short,
                    f"Reference Takc.exe decodes TAK 2.3.3 -{pr}",
                )

            x_out = tmp / f"pr_{pr}.takx"
            x_dec = tmp / f"pr_{pr}_takx.wav"
            rx_e = run_cmd([takc, "-e", "-x", f"-{pr}", "-overwrite", "-q", str(w_short), str(x_out)])
            rx_d = run_cmd([takc, "-d", "-md5", "-overwrite", "-q", str(x_out), str(x_dec)])
            check(
                rx_e.returncode == 0 and rx_d.returncode == 0 and read_wav_pcm(x_dec) == pcm_short,
                f"TAK-X -{pr} roundtrip",
            )

        # === 4. App3-E7: Previously untested CLI options & 8/32-bit containers ===
        print("\n=== 4. CLI Options (--in-format, -fsl#, -wm46, tags, 8/32-bit containers, .ape/.shn) ===")
        # --in-format=wav with non-WAV extension
        mystery_in = tmp / "audio_blob.dat"
        mystery_in.write_bytes(w_short.read_bytes())
        inf_out = tmp / "from_in_format.takx"
        inf_dec = tmp / "from_in_format.wav"
        ri1 = run_cmd([takc, "-e", "-x", "-p0", "--in-format=wav", "-overwrite", "-q", str(mystery_in), str(inf_out)])
        ri2 = run_cmd([takc, "-d", "-overwrite", "-q", str(inf_out), str(inf_dec)])
        check(
            ri1.returncode == 0 and ri2.returncode == 0 and read_wav_pcm(inf_dec) == pcm_short,
            "--in-format=wav decodes extensionless/unknown-extension WAV input",
        )

        # -fsl4096 and -fsl8192
        for fsl in (4096, 8192):
            fsl_tak = tmp / f"fsl_{fsl}.tak"
            fsl_dec = tmp / f"fsl_{fsl}.wav"
            rf1 = run_cmd([takc, "-e", "-tak", "-p1", f"-fsl{fsl}", "-overwrite", "-q", str(w_multi), str(fsl_tak)])
            rf2 = run_cmd([takc, "-d", "-overwrite", "-q", str(fsl_tak), str(fsl_dec)])
            fi = run_cmd([takc, "-fi", str(fsl_tak)]).stdout.decode(errors="replace")
            check(
                rf1.returncode == 0 and rf2.returncode == 0 and read_wav_pcm(fsl_dec) == pcm_multi
                and f"{fsl} samples per frame" in fi,
                f"-fsl{fsl} sets frame size and round-trips exact",
            )

        # -wm46 (46-byte wave metadata cap): verify a >46B WAV header is actually capped/omitted (App3-E7)
        wm_wav = tmp / "wm_big_hdr.wav"
        junk64 = b"JUNK" + struct.pack("<I", 56) + (b"TAKX_CAP" * 7)
        ba_s = 4
        fmt_s = b"fmt " + struct.pack("<IHHIIHH", 16, 1, 2, 44100, 44100 * ba_s, ba_s, 16)
        data_s = b"data" + struct.pack("<I", len(pcm_short)) + pcm_short
        body_s = b"WAVE" + fmt_s + junk64 + data_s
        wm_wav.write_bytes(b"RIFF" + struct.pack("<I", len(body_s)) + body_s)
        wm_tak = tmp / "wm46.tak"
        wm_dec = tmp / "wm46.wav"
        rw1 = run_cmd([takc, "-e", "-tak", "-p1", "-wm46", "-overwrite", "-q", str(wm_wav), str(wm_tak)])
        rw2 = run_cmd([takc, "-d", "-overwrite", "-q", str(wm_tak), str(wm_dec)])
        wm_fi = " ".join(run_cmd([takc, "-fi", str(wm_tak)]).stdout.decode(errors="replace").split())
        check(
            rw1.returncode == 0
            and rw2.returncode == 0
            and read_wav_pcm(wm_dec) == pcm_short
            and "Header 0, Footer 0 Bytes" in wm_fi,
            "-wm46 enforces 46-byte wave metadata cap and round-trips exact PCM",
            wm_fi[:120],
        )

        # .takx -> .tak tag propagation
        tag_takx = tmp / "tagged_src.takx"
        tag_tak = tmp / "tagged_dst.tak"
        rtg1 = run_cmd([takc, "-e", "-x", "-p0", "-tt", "ARTIST=CompatArtist", "-tt", "TITLE=CompatTitle",
                        "-overwrite", "-q", str(w_short), str(tag_takx)])
        rtg2 = run_cmd([takc, "-p0", "-overwrite", "-q", str(tag_takx), str(tag_tak)])
        raw_tak = tag_tak.read_bytes() if tag_tak.is_file() else b""
        check(
            rtg1.returncode == 0 and rtg2.returncode == 0
            and b"APETAGEX" in raw_tak and b"CompatArtist" in raw_tak and b"CompatTitle" in raw_tak,
            ".takx -> .tak propagates TagMeta into APEv2 footer",
        )

        # 8-bit and 32-bit native containers through .takx
        pcm8 = bytes([(128 + int(60 * math.sin(2 * math.pi * 440 * i / 44100))) & 0xFF for i in range(1024)])
        w8 = tmp / "u8_mono.wav"
        write_wav(w8, pcm8, 44100, 1, 8)
        tkx8 = tmp / "u8_mono.takx"
        check(run_cmd([takc, "-e", "-x", "-p0", "-overwrite", "-q", str(w8), str(tkx8)]).returncode == 0, "Encode 8-bit WAV -> .takx")
        for cname, ext in [("8-bit AIFF", ".aiff"), ("8-bit CAF", ".caf"), ("8-bit AU", ".au"), ("8-bit FLAC", ".flac")]:
            cf = tmp / f"c8{ext}"
            rt_x = tmp / f"c8_{ext[1:]}.takx"
            rt_w = tmp / f"c8_{ext[1:]}.wav"
            c1 = run_cmd([takc, "-d", "--backend=native", "-overwrite", "-q", str(tkx8), str(cf)])
            c2 = run_cmd([takc, "-e", "-x", "-p0", "--backend=native", "-overwrite", "-q", str(cf), str(rt_x)])
            c3 = run_cmd([takc, "-d", "-overwrite", "-q", str(rt_x), str(rt_w)])
            check(c1.returncode == 0 and c2.returncode == 0 and c3.returncode == 0 and read_wav_pcm(rt_w) == pcm8,
                  f"Native {cname} bidirectional bit-exact")

        pcm32 = b"".join(struct.pack("<ii", int(600000000 * math.sin(2 * math.pi * 440 * i / 48000)),
                                     int(500000000 * math.cos(2 * math.pi * 880 * i / 48000))) for i in range(1024))
        w32 = tmp / "i32_st.wav"
        write_wav(w32, pcm32, 48000, 2, 32)
        tkx32 = tmp / "i32_st.takx"
        check(run_cmd([takc, "-e", "-x", "-p0", "-overwrite", "-q", str(w32), str(tkx32)]).returncode == 0, "Encode 32-bit WAV -> .takx")
        for cname, ext in [("32-bit AIFF", ".aiff"), ("32-bit CAF", ".caf"), ("32-bit AU", ".au"), ("32-bit FLAC", ".flac")]:
            cf = tmp / f"c32{ext}"
            rt_x = tmp / f"c32_{ext[1:]}.takx"
            rt_w = tmp / f"c32_{ext[1:]}.wav"
            c1 = run_cmd([takc, "-d", "--backend=native", "-overwrite", "-q", str(tkx32), str(cf)])
            c2 = run_cmd([takc, "-e", "-x", "-p0", "--backend=native", "-overwrite", "-q", str(cf), str(rt_x)])
            c3 = run_cmd([takc, "-d", "-overwrite", "-q", str(rt_x), str(rt_w)])
            check(c1.returncode == 0 and c2.returncode == 0 and c3.returncode == 0 and read_wav_pcm(rt_w) == pcm32,
                  f"Native {cname} bidirectional bit-exact")

        # .ape / .shn FFmpeg decode-input probe (FFmpeg ships decoders but no encoders; check explicitly)
        if has_ffmpeg:
            enc_list = run_cmd(["ffmpeg", "-hide_banner", "-encoders"]).stdout.decode(errors="replace")
            for fmt_name, enc_key, ext in [("Monkey's Audio (.ape)", " ape ", ".ape"), ("Shorten (.shn)", " shorten ", ".shn")]:
                if enc_key in enc_list:
                    sf = tmp / f"src{ext}"
                    out_tkx = tmp / f"src_{ext[1:]}.takx"
                    out_w = tmp / f"src_{ext[1:]}.wav"
                    r_f = run_cmd(["ffmpeg", "-nostdin", "-y", "-v", "error", "-i", str(w_short), "-c:a", enc_key.strip(), str(sf)])
                    r_e = run_cmd([takc, "-e", "-x", "-p0", "-overwrite", "-q", str(sf), str(out_tkx)])
                    r_d = run_cmd([takc, "-d", "-overwrite", "-q", str(out_tkx), str(out_w)])
                    check(r_f.returncode == 0 and r_e.returncode == 0 and r_d.returncode == 0 and read_wav_pcm(out_w) == pcm_short,
                          f"{fmt_name} input via FFmpeg bridge")
                else:
                    skip(f"{fmt_name} input via FFmpeg bridge", f"FFmpeg has no '{enc_key.strip()}' encoder to generate test fixture")
        else:
            skip(".ape / .shn input via FFmpeg bridge", "ffmpeg not on PATH")

        # === 5. Step 8 CLI Safety, Output Atomicity, Raw Float, Limits, & UTF-8 Paths ===
        print("\n=== 5. CLI Safety, Output Atomicity, Raw Float, Limits & UTF-8 Paths ===")
        # App3-B10: reject non-TAK output extension in encode mode unless -tak/-x explicit
        bad_ext_out = tmp / "should_not_exist.wav"
        r_b10 = run_cmd([takc, str(w_short), str(bad_ext_out)])
        b10_err = r_b10.stderr.decode(errors="replace").lower()
        check(
            r_b10.returncode == 1 and not bad_ext_out.exists() and "two steps" in b10_err,
            "App3-B10: encode to non-TAK extension rejected with two-step route message",
        )

        # App3-B9: non-interactive overwrite returns exit 1 and preserves existing file
        keep_tak = tmp / "keep_existing.tak"
        keep_tak.write_bytes(b"KEEP_EXISTING_BYTES")
        r_b9 = subprocess.run([takc, "-e", "-p0", "-q", str(w_short), str(keep_tak)],
                              stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
        check(
            r_b9.returncode == 1 and keep_tak.read_bytes() == b"KEEP_EXISTING_BYTES",
            "App3-B9: non-interactive overwrite exits 1 and preserves destination",
        )

        # App3-B11: takc --seek=1000:5000 in.tak out.takx
        sk_cross = tmp / "seek_cross.takx"
        sk_cross_wav = tmp / "seek_cross.wav"
        r_b11_a = run_cmd([takc, "--seek=1000:5000", "-p0", "-overwrite", "-q", str(tak_st), str(sk_cross)])
        r_b11_b = run_cmd([takc, "-d", "-overwrite", "-q", str(sk_cross), str(sk_cross_wav)])
        check(
            r_b11_a.returncode == 0 and r_b11_b.returncode == 0
            and read_wav_pcm(sk_cross_wav) == pcm_multi[1000 * 4 : 5000 * 4],
            "App3-B11: --seek=1000:5000 .tak -> .takx succeeds and decodes exact slice",
        )

        # App3-B12: corrupt .takx on stdin leaves no partial output; bad WAV preserves existing .takx
        corrupt_out = tmp / "stdin_corrupt_out.wav"
        r_b12_a = subprocess.run([takc, "-d", "-x", "-overwrite", "-q", "-", str(corrupt_out)],
                                 input=b"TKX2\x00\x00BAD_CORRUPT_DATA", stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
        check(r_b12_a.returncode == 1 and not corrupt_out.exists(), "App3-B12: corrupt stdin .takx leaves no partial output")

        bad_wav = tmp / "bad_input.wav"
        bad_wav.write_bytes(b"RIFF\x10\x00\x00\x00WAVEfmt \x04\x00\x00\x00\x00\x00")
        keep_takx = tmp / "keep_existing.takx"
        keep_takx.write_bytes(b"ORIGINAL_TAKX_CONTENT")
        r_b12_b = run_cmd([takc, "-e", "-x", "-p0", "-overwrite", "-q", str(bad_wav), str(keep_takx)])
        check(
            r_b12_b.returncode == 1 and keep_takx.read_bytes() == b"ORIGINAL_TAKX_CONTENT",
            "App3-B12: failed TAK-X encode preserves pre-existing destination",
        )

        # App3-B14: -d --raw=44100:2:f32le x16.tak out.raw yields IEEE float32; raw .ulaw without --raw rejected
        raw_f32_out = tmp / "conv_f32.raw"
        r_b14_a = run_cmd([takc, "-d", "--raw=44100:2:f32le", "-overwrite", "-q", str(tak_st), str(raw_f32_out)])
        f32_ok = False
        if r_b14_a.returncode == 0 and raw_f32_out.is_file() and raw_f32_out.stat().st_size == 30000 * 2 * 4:
            first_f = struct.unpack_from("<f", raw_f32_out.read_bytes(), 0)[0]
            first_i16 = struct.unpack_from("<h", pcm_multi, 0)[0]
            f32_ok = abs(first_f - (first_i16 / 32768.0)) < 1e-4
        check(f32_ok, "App3-B14: -d --raw=44100:2:f32le converts 16-bit TAK to IEEE float32")

        raw_ulaw = tmp / "naked.ulaw"
        raw_ulaw.write_bytes(b"\x7f" * 128)
        r_b14_b = run_cmd([takc, "-e", "-x", "-p0", "-overwrite", "-q", str(raw_ulaw), str(tmp / "ulaw_fail.takx")])
        check(r_b14_b.returncode == 1 and "--raw" in r_b14_b.stderr.decode(errors="replace"),
              "App3-B14: raw .ulaw input without --raw rejected cleanly")

        # App3-B15: 8-channel .takx -> .tak rejected with 1..6 channels message before decoding
        pcm_8ch = b"\x00\x00" * (1024 * 8)
        w8ch = tmp / "eight_ch.wav"
        ba8 = 8 * 2
        guid_pcm = b"\x01\x00\x00\x00\x00\x00\x10\x00\x80\x00\x00\xAA\x00\x38\x9B\x71"
        fmt8 = struct.pack("<HHIIHHHHI", 0xFFFE, 8, 44100, 44100 * ba8, ba8, 16, 22, 16, 0) + guid_pcm
        w8ch.write_bytes(struct.pack("<4sI4s4sI", b"RIFF", 4 + 48 + 8 + len(pcm_8ch), b"WAVE", b"fmt ", 40) + fmt8 +
                         struct.pack("<4sI", b"data", len(pcm_8ch)) + pcm_8ch)
        tkx_8ch = tmp / "eight_ch.takx"
        check(run_cmd([takc, "-e", "-x", "-p0", "-overwrite", "-q", str(w8ch), str(tkx_8ch)]).returncode == 0,
              "Encode 8-channel WAV -> .takx")
        r_b15 = run_cmd([takc, "-p0", "-overwrite", "-q", str(tkx_8ch), str(tmp / "eight_ch.tak")])
        check(r_b15.returncode == 1 and "1..6" in r_b15.stderr.decode(errors="replace"),
              "App3-B15: 8-channel .takx -> .tak reports 1..6 channel limit")

        # App3-B13 & App3-B16: unified -tn (1..64) and --max-decode-taps (0 or 4..256)
        check(run_cmd([takc, "-e", "-x", "-p0", "-tn65", "-overwrite", "-q", str(w_short), str(tmp / "tn_bad.takx")]).returncode == 1,
              "App3-B13: -tn65 rejected (>64)")
        check(run_cmd([takc, "-e", "-x", "-p0", "--max-decode-taps=2", "-overwrite", "-q", str(w_short), str(tmp / "taps_bad.takx")]).returncode == 1,
              "App3-B16: --max-decode-taps=2 rejected (not 0 or 4..256)")
        check(run_cmd([takc, "-e", "-x", "-p0", "--max-decode-taps=0", "-overwrite", "-q", str(w_short), str(tmp / "taps_0.takx")]).returncode == 0,
              "App3-B16: --max-decode-taps=0 accepted")

        # Part A §10: UTF-8 non-ASCII filename round-trip (verifies Windows wmain + UTF-8 manifest)
        u_wav = tmp / "café_αβγ_テスト.wav"
        u_takx = tmp / "café_αβγ_テスト.takx"
        u_dec = tmp / "café_αβγ_テスト_dec.wav"
        u_wav.write_bytes(w_short.read_bytes())
        ru1 = run_cmd([takc, "-e", "-x", "-p0", "-overwrite", "-q", str(u_wav), str(u_takx)])
        ru2 = run_cmd([takc, "-d", "-md5", "-overwrite", "-q", str(u_takx), str(u_dec)])
        check(
            ru1.returncode == 0 and ru2.returncode == 0 and u_dec.is_file() and u_dec.read_bytes() == u_wav.read_bytes(),
            "UTF-8 non-ASCII filename round-trip (café_αβγ_テスト)",
        )

        # D5 regression: 8-bit >65536 Hz hybrid -p4 -lossy2 -c keeps main and correction frame sizes aligned
        pcm8_96k = bytes([(128 + int(80 * math.sin(2 * math.pi * 1000 * i / 96000))) & 0xFF for i in range(20000)])
        w8_96k = tmp / "u8_96k.wav"
        write_wav(w8_96k, pcm8_96k, 96000, 1, 8)
        hyb8_tak = tmp / "u8_96k_hyb.tak"
        hyb8_dec = tmp / "u8_96k_hyb_dec.wav"
        rh1 = run_cmd([takc, "-e", "-tak", "-p4", "-lossy2", "-c", "-overwrite", "-q", str(w8_96k), str(hyb8_tak)])
        rh2 = run_cmd([takc, "-d", "-c", "-overwrite", "-q", str(hyb8_tak), str(hyb8_dec)])
        check(
            rh1.returncode == 0 and rh2.returncode == 0 and read_wav_pcm(hyb8_dec) == pcm8_96k,
            "D5: 8-bit 96 kHz -p4 -lossy2 -c hybrid round-trips bit-exact",
        )

        # D10 / N2 regression: valid-header WAV with -ihs and 2 trailing partial-sample bytes (5000*4 + 2)
        # passes read_wav_header, opens the output file, writes TAK header & frame 0, then throws
        # "Input ends with an incomplete audio sample" mid-stream.
        # Pre-D10 code truncated the existing destination in place; fixed code preserves it intact.
        trunc_wav = tmp / "trunc_mid.wav"
        claimed_data = 20000 * 4
        hdr44 = struct.pack(
            "<4sI4s4sIHHIIHH4sI",
            b"RIFF", 36 + claimed_data, b"WAVE", b"fmt ", 16, 1, 2, 44100, 44100 * 4, 4, 16, b"data", claimed_data
        )
        trunc_wav.write_bytes(hdr44 + pcm_multi[: 5000 * 4 + 2])
        keep_tak = tmp / "keep_existing.tak"
        sentinel = b"EXISTING-TAK-SENTINEL-DO-NOT-CLOBBER"
        keep_tak.write_bytes(sentinel)
        r_trunc = run_cmd([takc, "-e", "-tak", "-ihs", "-p0", "-tn1", "-overwrite", "-q", str(trunc_wav), str(keep_tak)])
        check(
            r_trunc.returncode != 0
            and b"incomplete audio sample" in r_trunc.stderr.lower()
            and keep_tak.is_file()
            and keep_tak.read_bytes() == sentinel,
            "D10/N2: mid-stream -ihs incomplete-sample TAK -overwrite preserves pre-existing destination file",
        )

        # D10 remainder: .tak decode must use a unique sibling temp name and never clobber user's <out>.tmp file.
        dec_out = tmp / "dec_keep_tmp.wav"
        user_tmp = tmp / "dec_keep_tmp.wav.tmp"
        tmp_sentinel = b"USER-TMP-FILE-DO-NOT-CLOBBER"
        user_tmp.write_bytes(tmp_sentinel)
        r_dtmp = run_cmd([takc, "-d", "-overwrite", "-q", str(tak_st), str(dec_out)])
        check(
            r_dtmp.returncode == 0 and user_tmp.is_file() and user_tmp.read_bytes() == tmp_sentinel,
            "D10: .tak decode uses unique temp name and preserves pre-existing <out>.tmp",
        )

        # A .tak that is decoded with several threads needs none of them: it goes on with those that start. When there
        # is no memory for the work itself, that is an error, and no part of the output stays.
        if sys.platform == "linux":
            import resource

            def threads_of_this_user() -> int:
                count = 0
                for process in Path("/proc").glob("[0-9]*"):
                    try:
                        if process.stat().st_uid == os.getuid():
                            count += len(list((process / "task").iterdir()))
                    except OSError:
                        pass  # it has ended
                return count

            few_wav, few_tak, few_out = tmp / "few.wav", tmp / "few.tak", tmp / "few_out.wav"
            write_wav(few_wav, pcm_multi, 44100, 2, 16)
            r_few = run_cmd([takc, "-e", "-tak", "-p0", "-fsl512", "-overwrite", "-q", str(few_wav), str(few_tak)])

            def takc_within(limit: int, value: int, *args: str) -> subprocess.CompletedProcess[bytes]:
                return subprocess.run(
                    [str(takc), *args],
                    capture_output=True,
                    check=False,
                    preexec_fn=lambda: resource.setrlimit(limit, (value, resource.getrlimit(limit)[1])),
                )

            def decode_within(limit: int, value: int, threads: int) -> subprocess.CompletedProcess[bytes]:
                few_out.unlink(missing_ok=True)
                return takc_within(limit, value, "-d", f"-tn{threads}", "-q", str(few_tak), str(few_out))

            errors = []
            for spare in (-1000, 2, 4, 8, 16):
                r_few = decode_within(resource.RLIMIT_NPROC, max(1, threads_of_this_user() + spare), 32)
                if r_few.returncode != 0 or few_out.read_bytes() != few_wav.read_bytes():
                    errors.append(f"{spare} more: {r_few.returncode} {r_few.stderr[-120:]!r}")
            check(not errors, "a .tak is decoded with the threads that start, however few", "; ".join(errors)[:600])

            # Below the first limit, the system cannot even load the program.
            loads = next((mib for mib in range(1, 256) if takc_within(resource.RLIMIT_AS, mib << 20, "-h").returncode == 0), 0)
            enough = next(
                (mib for mib in range(loads, 1024) if decode_within(resource.RLIMIT_AS, mib << 20, 1).returncode == 0), 0
            )
            errors = []
            for mib in [*range(loads + 2, enough, 1), *range(enough, enough + 160, 4)]:
                r_few = decode_within(resource.RLIMIT_AS, mib << 20, 32)
                if r_few.returncode == 0:
                    ok = few_out.read_bytes() == few_wav.read_bytes()
                else:
                    ok = r_few.returncode > 0 and not list(tmp.glob("few_out.wav*"))
                if not ok:
                    errors.append(f"{mib} MiB of {enough}: {r_few.returncode} {r_few.stderr[-120:]!r}")
            check(
                0 < loads < enough and not errors,
                "a .tak that is decoded with too little memory gives an error and leaves no file",
                "; ".join(errors)[:600],
            )

        # D17: verify committed ref/*.tak fixtures preserve odd/partial-frame/metadata properties
        r_d17 = run_cmd([sys.executable, str(ROOT / "tests" / "regenerate_ref_fixtures.py"), "--verify-only", "--takc", str(takc)])
        check(
            r_d17.returncode == 0,
            "D17: ref/*.tak fixtures preserve odd-length and partial-final-frame edge cases",
            r_d17.stderr.decode(errors="replace")[:160],
        )

        # App3-A2 & D21: verify --help documents exit codes and -md5 distinction
        r_hlp = run_cmd([takc, "-h"])
        hlp_txt = (r_hlp.stdout + r_hlp.stderr).decode(errors="replace")
        check(
            "Exit codes: 0 on success, 1 on any error" in hlp_txt
            and ".takx always verifies stored MD5" in hlp_txt,
            "App3-A2/D21: --help documents exit codes and .tak vs .takx -md5 behavior",
        )

    print(f"\nSUMMARY [tak_compat_extended]: PASS={passed}, FAIL={failed}, SKIP={skipped}, TOTAL={passed + failed}")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
