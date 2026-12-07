#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Comprehensive cross-platform verification suite for multi-format lossless & lossy CLI support.
Uses Python standard library only (zero external Python package dependencies)."""
import array
import math
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def resolve_takc() -> str:
    env_bin = os.environ.get("TAKC_BIN")
    if env_bin and os.path.exists(env_bin):
        return env_bin
    for rel in ("build/bin/takc.exe", "build/bin/Release/takc.exe", "build/bin/takc", "takc.exe", "takc"):
        p = os.path.join(ROOT, rel)
        if os.path.exists(p):
            return p
    return os.path.join(ROOT, "build", "bin", "takc")


TAKC = sys.argv[1] if len(sys.argv) > 1 else resolve_takc()
REF_TAKC = os.environ.get("TAKC_EXE", os.path.join(ROOT, "Reference", "Applications", "Takc.exe"))


def resolve_ref_cmd(path: str):
    if not path or not os.path.exists(path):
        return None
    if os.name == "nt":
        return [path]
    if path.lower().endswith(".exe"):
        return ["wine", path] if shutil.which("wine") else None
    return [path]


REF_CMD = resolve_ref_cmd(REF_TAKC)
HAS_REF = REF_CMD is not None
HAS_FFMPEG = (shutil.which("ffmpeg") is not None and shutil.which("ffprobe") is not None)

passed = 0
failed = 0
skipped = 0


def check(cond: bool, label: str, detail: str = "") -> None:
    global passed, failed
    if cond:
        passed += 1
        print(f"  [PASS] {label}" + (f" ({detail})" if detail else ""))
    else:
        failed += 1
        print(f"  [FAIL] {label}" + (f" ({detail})" if detail else ""))


def skip_test(label: str, reason: str) -> None:
    global skipped
    skipped += 1
    print(f"  [SKIP] {label} ({reason})")


def run(args, stdin_bytes=None, env=None):
    return subprocess.run(args, input=stdin_bytes, capture_output=True, env=env)


def verify_tak_stream(tak_path: str) -> bool:
    if REF_CMD:
        ref_env = {**os.environ, "WINEDEBUG": "-all"}
        ref_arg = tak_path
        if REF_CMD[0] == "wine" and os.path.isabs(tak_path):
            wp = run(["winepath", "-w", tak_path], env=ref_env)
            ref_arg = wp.stdout.decode(errors="replace").strip() if wp.returncode == 0 else ("Z:" + tak_path.replace("/", "\\"))
        return run(REF_CMD + ["-t", "-silent", ref_arg], env=ref_env).returncode == 0
    return run([TAKC, "-t", "-md5", "-silent", tak_path]).returncode == 0


def clamp_int(v: int, lo: int, hi: int) -> int:
    return lo if v < lo else (hi if v > hi else v)


def write_wav(path: str, pcm_bytes: bytes, sr: int, ch: int, bps: int, is_float: bool = False, extra_tail: bytes = b"") -> None:
    ba = ch * (bps // 8)
    br = sr * ba
    ext = ch > 2
    fmt_sz = 40 if ext else 16
    if ext:
        guid = (b"\x03\x00\x00\x00\x00\x00\x10\x00\x80\x00\x00\xAA\x00\x38\x9B\x71"
                if is_float else
                b"\x01\x00\x00\x00\x00\x00\x10\x00\x80\x00\x00\xAA\x00\x38\x9B\x71")
        fmt_body = struct.pack("<HHIIHHHHI", 0xFFFE, ch, sr, br, ba, bps, 22, bps, 0) + guid
    else:
        fmt_body = struct.pack("<HHIIHH", 3 if is_float else 1, ch, sr, br, ba, bps)
    dlen = len(pcm_bytes)
    pad = b"\x00" if (dlen & 1) else b""
    riff_sz = 4 + (8 + fmt_sz) + (8 + dlen + len(pad)) + len(extra_tail)
    with open(path, "wb") as f:
        f.write(struct.pack("<4sI4s", b"RIFF", riff_sz, b"WAVE"))
        f.write(struct.pack("<4sI", b"fmt ", fmt_sz) + fmt_body)
        f.write(struct.pack("<4sI", b"data", dlen) + pcm_bytes + pad + extra_tail)


def read_wav_pcm(path: str) -> bytes:
    b = open(path, "rb").read()
    pos = 12
    while pos + 8 <= len(b):
        cid = b[pos:pos + 4]
        csz = struct.unpack_from("<I", b, pos + 4)[0]
        pos += 8
        if cid == b"data":
            return b[pos:pos + csz]
        pos += csz + (csz & 1)
    raise RuntimeError(f"No data chunk in {path}")


def ffmpeg_decode_raw(path: str, fmt: str) -> bytes:
    r = run(["ffmpeg", "-nostdin", "-v", "error", "-i", path, "-f", fmt, "-acodec", f"pcm_{fmt}", "-"])
    if r.returncode != 0:
        raise RuntimeError(f"ffmpeg decode failed on {path}: {r.stderr.decode(errors='replace')}")
    return r.stdout


def snr_db_i16(ref_bytes: bytes, tst_bytes: bytes) -> float:
    a = array.array("h")
    a.frombytes(ref_bytes)
    b = array.array("h")
    b.frombytes(tst_bytes)
    if sys.byteorder != "little":
        a.byteswap()
        b.byteswap()
    n = min(len(a), len(b))
    if n < 2000:
        return 0.0
    max_lag = min(6000, n // 4)
    # Fast coarse-to-fine alignment search over a representative 8000-sample interior window
    win_start = max_lag
    win_len = min(8000, n - 2 * max_lag)

    def eval_lag(lag: int, stride: int) -> float:
        sp = 1e-12
        ep = 1e-12
        for i in range(win_start, win_start + win_len, stride):
            av = float(a[i])
            d = av - float(b[i + lag])
            sp += av * av
            ep += d * d
        return 10.0 * math.log10(sp / ep)

    # Coarse scan (step 24 int16 = 12 stereo frames, subsampled stride 16) + exact zero-lag check
    best_lag = 0
    best_s = eval_lag(0, 16)
    for lag in range(-max_lag, max_lag + 1, 24):
        s = eval_lag(lag, 16)
        if s > best_s:
            best_s = s
            best_lag = lag
    # Fine scan (exact stereo frame step 2) around best coarse lag
    lo = max(-max_lag, best_lag - 32)
    hi = min(max_lag, best_lag + 32)
    best_snr = -999.0
    for lag in range(lo, hi + 1, 2):
        s = eval_lag(lag, 2)
        if s > best_snr:
            best_snr = s
    return best_snr


def main() -> int:
    rng = random.Random(20261202)
    sr = 44100
    n = int(sr * 1.25)
    two_pi_sr = 2.0 * math.pi / sr
    sig_l = [0.0] * n
    sig_r = [0.0] * n
    for i in range(n):
        ti = two_pi_sr * i
        sig_l[i] = (0.42 * math.sin(220.0 * ti) + 0.24 * math.sin(660.0 * ti + 0.3) +
                    0.12 * math.sin(1760.0 * ti) + 0.015 * rng.gauss(0.0, 1.0))
        sig_r[i] = (0.39 * math.sin(220.0 * ti + 0.15) + 0.22 * math.sin(550.0 * ti) +
                    0.14 * math.sin(1320.0 * ti + 0.7) + 0.015 * rng.gauss(0.0, 1.0))
    for i in range(n // 2, n // 2 + 1024):
        sig_l[i] += 0.25 * rng.gauss(0.0, 1.0)
        sig_r[i] -= 0.20 * rng.gauss(0.0, 1.0)

    a16 = array.array("h", [0]) * (n * 2)
    for i in range(n):
        a16[i * 2] = clamp_int(int(round(sig_l[i] * 32767.0)), -32768, 32767)
        a16[i * 2 + 1] = clamp_int(int(round(sig_r[i] * 32767.0)), -32768, 32767)
    if sys.byteorder != "little":
        a16.byteswap()
    pcm16 = a16.tobytes()

    pcm8 = bytes(clamp_int(int(round(sig_l[i] * 120.0 + 128.0)), 0, 255) for i in range(22050))

    n6 = 16384
    raw24 = bytearray(n6 * 6 * 3)
    off = 0
    for i in range(n6):
        ti = 2.0 * math.pi * i / 48000.0
        for c in range(6):
            iv = clamp_int(int(round(0.5 * math.sin(110.0 * (c + 1) * ti) * 8388607.0)), -8388608, 8388607)
            u = iv & 0xFFFFFF
            raw24[off] = u & 0xFF
            raw24[off + 1] = (u >> 8) & 0xFF
            raw24[off + 2] = (u >> 16) & 0xFF
            off += 3
    pcm24_6 = bytes(raw24)

    a32 = array.array("i", [0]) * (22050 * 2)
    af32 = array.array("f", [0.0]) * (22050 * 2)
    af64 = array.array("d", [0.0]) * (22050 * 2)
    for i in range(22050):
        a32[i * 2] = clamp_int(int(round(sig_l[i] * 2147483000.0)), -2147483648, 2147483647)
        a32[i * 2 + 1] = clamp_int(int(round(sig_r[i] * 2147483000.0)), -2147483648, 2147483647)
        af32[i * 2], af32[i * 2 + 1] = sig_l[i], sig_r[i]
        af64[i * 2], af64[i * 2 + 1] = sig_l[i], sig_r[i]
    if sys.byteorder != "little":
        a32.byteswap()
        af32.byteswap()
        af64.byteswap()
    pcm32 = a32.tobytes()
    pcm_f32 = af32.tobytes()
    pcm_f64 = af64.tobytes()

    with tempfile.TemporaryDirectory() as tmp:
        w16 = os.path.join(tmp, "src16.wav")
        w8 = os.path.join(tmp, "src8.wav")
        w24_6 = os.path.join(tmp, "src24_6ch.wav")
        w32 = os.path.join(tmp, "src32.wav")
        wf32 = os.path.join(tmp, "srcf32.wav")
        wf64 = os.path.join(tmp, "srcf64.wav")
        custom_tail = b"LIST\x10\x00\x00\x00INFOISFT\x04\x00\x00\x00TAK\x00"
        write_wav(w16, pcm16, sr, 2, 16, extra_tail=custom_tail)
        write_wav(w8, pcm8, 22050, 1, 8)
        write_wav(w24_6, pcm24_6, 48000, 6, 24)
        write_wav(w32, pcm32, 44100, 2, 32)
        write_wav(wf32, pcm_f32, 44100, 2, 32, is_float=True)
        write_wav(wf64, pcm_f64, 44100, 2, 64, is_float=True)

        base_tak = os.path.join(tmp, "base16.tak")
        base_takx = os.path.join(tmp, "base16.takx")
        check(run([TAKC, "-e", "-p2", "-md5", "-tt", "ARTIST=Test Artist", "-tt", "TITLE=Test Track",
                   "-overwrite", "-q", w16, base_tak]).returncode == 0, "baseline 16-bit .tak encode")
        fi_tak = run([TAKC, "-fi", base_tak]).stdout.decode(errors="replace")
        check("Test Artist" in fi_tak and "Test Track" in fi_tak,
              "-fi displays APEv2 metadata tags on .tak files")
        check(run([TAKC, "-e", "-x", "-p2", "-tt", "ARTIST=Test Artist", "-tt", "TITLE=Test Track",
                   "-overwrite", "-q", w16, base_takx]).returncode == 0, "baseline 16-bit .takx encode")

        print("\n=== 1. Built-In Native RFC 9639 FLAC & Uncompressed Containers (--backend=native) ===")
        nat_flac16 = os.path.join(tmp, "nat16.flac")
        r = run([TAKC, "-d", "--backend=native", "-overwrite", "-q", base_takx, nat_flac16])
        check(r.returncode == 0 and os.path.exists(nat_flac16), "TAK-X -> Native FLAC 16-bit stereo encode")
        if HAS_FFMPEG:
            check(ffmpeg_decode_raw(nat_flac16, "s16le") == pcm16,
                  "FFmpeg independently validates Native FLAC bitstream + CRC-8/16 + MD5")

        r_fi_fl = run([TAKC, "-fi", nat_flac16])
        fi_fl_txt = r_fi_fl.stdout.decode(errors="replace")
        check(r_fi_fl.returncode == 0 and "FLAC" in fi_fl_txt and "Test Artist" in fi_fl_txt,
              "-fi natively inspects FLAC metadata & VorbisComment tags")

        tak_from_flac = os.path.join(tmp, "from_nat_flac.tak")
        takx_from_flac = os.path.join(tmp, "from_nat_flac.takx")
        check(run([TAKC, "--backend=native", "-p2", "-md5", "-overwrite", "-q", nat_flac16, tak_from_flac]).returncode == 0
              and verify_tak_stream(tak_from_flac),
              "Native FLAC -> TAK 2.3.3 auto-encode + integrity verify")
        check(run([TAKC, "--backend=native", "-p2", "-overwrite", "-q", nat_flac16, takx_from_flac]).returncode == 0,
              "Native FLAC -> TAK-X auto-encode")
        dec_f_wav = os.path.join(tmp, "from_nat_flac_dec.wav")
        check(run([TAKC, "-d", "-overwrite", "-q", tak_from_flac, dec_f_wav]).returncode == 0 and
              read_wav_pcm(dec_f_wav) == pcm16, "Native FLAC -> .tak -> WAV 100% bit-exact PCM")

        for lbl, wsrc, raw_ref, f_fmt, use_x in [
            ("8-bit mono", w8, pcm8, "u8", False),
            ("24-bit 6-ch", w24_6, pcm24_6, "s24le", False),
            ("32-bit stereo", w32, pcm32, "s32le", True),
        ]:
            tx = os.path.join(tmp, f"fl_{f_fmt}." + ("takx" if use_x else "tak"))
            fl_out = os.path.join(tmp, f"fl_{f_fmt}.flac")
            tx2 = os.path.join(tmp, f"fl2_{f_fmt}." + ("takx" if use_x else "tak"))
            w_out = os.path.join(tmp, f"fl_{f_fmt}_out.wav")
            ok1 = run([TAKC, "-e", "-p2", "-overwrite", "-q", wsrc, tx]).returncode == 0
            ok2 = run([TAKC, "-d", "--backend=native", "-overwrite", "-q", tx, fl_out]).returncode == 0
            ff_ok = (ffmpeg_decode_raw(fl_out, f_fmt) == raw_ref) if (ok2 and HAS_FFMPEG) else ok2
            ok3 = run([TAKC, "--backend=native", "-p2", "-overwrite", "-q", fl_out, tx2]).returncode == 0
            ok4 = run([TAKC, "-d", "-overwrite", "-q", tx2, w_out]).returncode == 0
            check(ok1 and ok2 and ff_ok and ok3 and ok4 and read_wav_pcm(w_out) == raw_ref,
                  f"Native FLAC {lbl} bidirectional roundtrip")

        takx_f32 = os.path.join(tmp, "srcf32.takx")
        takx_f64 = os.path.join(tmp, "srcf64.takx")
        tak_24 = os.path.join(tmp, "src24_6ch.tak")
        run([TAKC, "-e", "-x", "-p1", "-overwrite", "-q", wf32, takx_f32])
        run([TAKC, "-e", "-x", "-p1", "-overwrite", "-q", wf64, takx_f64])
        run([TAKC, "-e", "-p1", "-overwrite", "-q", w24_6, tak_24])

        for cname, ext, src_tk, ref_pcm, extra_flags in [
            ("AIFF 16-bit", ".aiff", base_tak, pcm16, []),
            ("AIFF 24-bit 6ch", ".aiff", tak_24, pcm24_6, []),
            ("AIFC Float32", ".aifc", takx_f32, pcm_f32, []),
            ("AIFC Float64", ".aifc", takx_f64, pcm_f64, []),
            ("Sony Wave64 24-bit 6ch", ".w64", tak_24, pcm24_6, []),
            ("Sony Wave64 Float64", ".w64", takx_f64, pcm_f64, []),
            ("Apple CAF 24-bit 6ch", ".caf", tak_24, pcm24_6, []),
            ("Apple CAF Float32", ".caf", takx_f32, pcm_f32, []),
            ("Sun/NeXT AU 16-bit", ".au", base_tak, pcm16, []),
            ("Sun/NeXT AU Float32", ".au", takx_f32, pcm_f32, []),
            ("EBU RF64 16-bit", ".rf64", base_tak, pcm16, []),
            ("Raw 44.1kHz s16le", ".raw", base_tak, pcm16, ["--raw=44100:2:s16le"]),
            ("Raw 44.1kHz f32be", ".pcm", takx_f32, pcm_f32, ["--raw=44100:2:f32be"]),
        ]:
            cfile = os.path.join(tmp, f"cont_{cname.replace(' ', '_').replace('/', '_')}{ext}")
            rt_tk = cfile + (".takx" if src_tk.endswith(".takx") else ".tak")
            rt_wav = cfile + ".rt.wav"
            r1 = run([TAKC, "-d", "--backend=native", "-overwrite", "-q"] + extra_flags + [src_tk, cfile])
            r2 = run([TAKC, "-e", "--backend=native", "-p1", "-overwrite", "-q"] + extra_flags + [cfile, rt_tk])
            r3 = run([TAKC, "-d", "-overwrite", "-q", rt_tk, rt_wav])
            check(r1.returncode == 0 and r2.returncode == 0 and r3.returncode == 0 and read_wav_pcm(rt_wav) == ref_pcm,
                  f"Native {cname} ({ext}) bidirectional roundtrip")

        print("\n=== 2. Built-In Native Lossy Codecs: QOA, G.711 (mu-law/A-law), IMA/MS-ADPCM ===")
        for lname, ext, extra_d, extra_e, min_snr in [
            ("Quite OK Audio (QOA)", ".qoa", [], [], 25.0),
            ("Raw ITU-T G.711 mu-law", ".ulaw", [], ["--raw=44100:2:ulaw"], 32.0),
            ("Raw ITU-T G.711 A-law", ".alaw", [], ["--raw=44100:2:alaw"], 32.0),
            ("WAV G.711 mu-law", ".wav", ["-oc=ulaw"], [], 32.0),
            ("WAV G.711 A-law", ".wav", ["-oc=alaw"], [], 32.0),
            ("WAV IMA-ADPCM (0x0011)", ".wav", ["-oc=adpcm"], [], 24.0),
            ("AIFC G.711 mu-law", ".aifc", ["-oc=ulaw"], [], 32.0),
            ("AU G.711 A-law", ".au", ["-oc=alaw"], [], 32.0),
        ]:
            lfile = os.path.join(tmp, f"lossy_nat_{lname[:10].replace(' ', '_')}{ext}")
            tk_out = lfile + ".tak"
            tkx_out = lfile + ".takx"
            w_from_tak = lfile + ".from_tak.wav"
            w_from_takx = lfile + ".from_takx.wav"
            r1 = run([TAKC, "-d", "--backend=native", "-overwrite", "-q"] + extra_d + [base_tak, lfile])
            r2 = run([TAKC, "-e", "--backend=native", "-p1", "-overwrite", "-q"] + extra_e + [lfile, tk_out])
            r3 = run([TAKC, "-e", "--backend=native", "-p1", "-overwrite", "-q"] + extra_e + [lfile, tkx_out])
            r4 = run([TAKC, "-d", "-overwrite", "-q", tk_out, w_from_tak])
            r5 = run([TAKC, "-d", "-overwrite", "-q", tkx_out, w_from_takx])
            ok = (r1.returncode == 0 and r2.returncode == 0 and r3.returncode == 0 and
                  r4.returncode == 0 and r5.returncode == 0)
            snr = snr_db_i16(pcm16, read_wav_pcm(w_from_tak)) if ok else -999.0
            exact_pair = (read_wav_pcm(w_from_tak) == read_wav_pcm(w_from_takx)) if ok else False
            check(ok and exact_pair and snr >= min_snr,
                  f"Native {lname} bidirectional (.tak & .takx)", f"SNR={snr:.1f} dB")

        if HAS_FFMPEG:
            ms_adpcm_wav = os.path.join(tmp, "ms_adpcm.wav")
            run(["ffmpeg", "-nostdin", "-y", "-v", "error", "-i", w16, "-c:a", "adpcm_ms", ms_adpcm_wav])
            ms_tak = os.path.join(tmp, "ms_adpcm.tak")
            ms_dec = os.path.join(tmp, "ms_adpcm_dec.wav")
            check(run([TAKC, "-e", "--backend=native", "-p1", "-overwrite", "-q", ms_adpcm_wav, ms_tak]).returncode == 0 and
                  run([TAKC, "-d", "-overwrite", "-q", ms_tak, ms_dec]).returncode == 0 and
                  snr_db_i16(pcm16, read_wav_pcm(ms_dec)) >= 22.0,
                  "Native MS-ADPCM (0x0002) WAV decode -> TAK 2.3.3")

            print("\n=== 3. FFmpeg Bridge Lossless Formats: WavPack, ALAC, TTA, FLAC ===")
            for fname, ext, src_tk, ref_pcm in [
                ("WavPack 16-bit", ".wv", base_tak, pcm16),
                ("WavPack 24-bit 6ch", ".wv", tak_24, pcm24_6),
                ("WavPack Float32", ".wv", takx_f32, pcm_f32),
                ("Apple Lossless (.m4a)", ".m4a", base_tak, pcm16),
                ("Apple Lossless (.alac)", ".alac", tak_24, pcm24_6),
                ("True Audio (.tta)", ".tta", base_tak, pcm16),
                ("FFmpeg FLAC (--backend=ffmpeg)", ".flac", tak_24, pcm24_6),
            ]:
                extra = ["--backend=ffmpeg"] if "FFmpeg FLAC" in fname else []
                ffile = os.path.join(tmp, f"ff_ll_{fname[:12].replace(' ', '_').replace('(', '')}{ext}")
                rt_tk = ffile + (".takx" if src_tk.endswith(".takx") else ".tak")
                rt_wav = ffile + ".rt.wav"
                r1 = run([TAKC, "-d", "-overwrite", "-q"] + extra + [src_tk, ffile])
                r2 = run([TAKC, "-p1", "-overwrite", "-q"] + extra + [ffile, rt_tk])
                r3 = run([TAKC, "-d", "-overwrite", "-q", rt_tk, rt_wav])
                check(r1.returncode == 0 and r2.returncode == 0 and r3.returncode == 0 and read_wav_pcm(rt_wav) == ref_pcm,
                      f"{fname} bidirectional bit-exact roundtrip")

            print("\n=== 4. FFmpeg Bridge Lossy Formats: MP3, Opus, Ogg Vorbis, AAC, AC-3, E-AC-3, MP2, WMA ===")
            enc_list = run(["ffmpeg", "-hide_banner", "-encoders"]).stdout.decode(errors="replace")
            for lname, ext, d_flags, min_snr, req_enc in [
                ("MP3 LAME VBR -V=2", ".mp3", ["-V=2"], 22.0, "libmp3lame"),
                ("MP3 CBR -b=256k", ".mp3", ["-b=256k"], 24.0, "libmp3lame"),
                ("Opus -b=160k (44.1k->48k)", ".opus", ["-b=160k"], 18.0, "libopus"),
                ("Ogg Vorbis -V=6", ".ogg", ["-V=6"], 22.0, "libvorbis"),
                ("AAC ADTS -b=192k", ".aac", ["-b=192k"], 20.0, " aac "),
                ("M4A AAC (-oc=aac -b=192k)", ".m4a", ["-oc=aac", "-b=192k"], 20.0, " aac "),
                ("Dolby AC-3 -b=384k", ".ac3", ["-b=384k"], 22.0, " ac3 "),
                ("Dolby E-AC-3 -b=384k", ".eac3", ["-b=384k"], 22.0, " eac3 "),
                ("MPEG Layer II (.mp2)", ".mp2", ["-b=256k"], 22.0, " mp2 "),
                ("Windows Media Audio (.wma)", ".wma", ["-b=192k"], 20.0, " wmav2 "),
            ]:
                if req_enc not in enc_list:
                    skip_test(f"{lname} bidirectional (.takx -> {ext} -> .tak + .takx)",
                              f"FFmpeg missing encoder '{req_enc.strip()}'")
                    continue
                lfile = os.path.join(tmp, f"ff_lossy_{lname[:10].replace(' ', '_')}{ext}")
                tk_out = lfile + ".tak"
                tkx_out = lfile + ".takx"
                r1 = run([TAKC, "-d", "-overwrite", "-q"] + d_flags + [base_takx, lfile])
                r2 = run([TAKC, "-p1", "-overwrite", "-q", lfile, tk_out])
                r3 = run([TAKC, "-x", "-p1", "-lossy3", "-overwrite", "-q", lfile, tkx_out])
                ok = (r1.returncode == 0 and r2.returncode == 0 and r3.returncode == 0 and verify_tak_stream(tk_out))
                snr = 0.0
                if ok and "Opus" not in lname:
                    w_chk = lfile + ".chk.wav"
                    run([TAKC, "-d", "--pcm-bits=16", "-overwrite", "-q", tk_out, w_chk])
                    snr = snr_db_i16(pcm16, read_wav_pcm(w_chk))
                check(ok and ("Opus" in lname or snr >= min_snr),
                      f"{lname} bidirectional (.takx -> {ext} -> .tak + .takx)",
                      f"size={os.path.getsize(lfile) if os.path.exists(lfile) else 0} B" + (f", SNR={snr:.1f} dB" if snr else ""))

        print("\n=== 5. Direct .tak <-> .takx Transcoding, Tag Propagation, --seek & Stdin/Stdout Pipes ===")
        xtakx = os.path.join(tmp, "cross16.takx")
        xtak_back = os.path.join(tmp, "cross16_back.tak")
        xwav_back = os.path.join(tmp, "cross16_back.wav")
        r_c1 = run([TAKC, "-p2", "-overwrite", "-q", base_tak, xtakx])
        r_c2 = run([TAKC, "-p2", "-md5", "-overwrite", "-q", xtakx, xtak_back])
        r_c3 = run([TAKC, "-d", "-overwrite", "-q", xtak_back, xwav_back])
        check(r_c1.returncode == 0 and r_c2.returncode == 0 and r_c3.returncode == 0 and verify_tak_stream(xtak_back) and
              open(xwav_back, "rb").read() == open(w16, "rb").read(),
              "Direct .tak -> .takx -> .tak preserves 100% whole-file WAV bytes")

        fi_x = run([TAKC, "-fi", xtakx]).stdout.decode(errors="replace")
        check("Test Artist" in fi_x and "Test Track" in fi_x, "APEv2 tags preserved across .tak -> .takx transcoding")

        tagged_flac = os.path.join(tmp, "tagged_out.flac")
        run([TAKC, "-d", "--backend=native", "-overwrite", "-q", xtakx, tagged_flac])
        fi_tf = run([TAKC, "-fi", tagged_flac]).stdout.decode(errors="replace")
        check("Test Artist" in fi_tf and "Test Track" in fi_tf,
              "TAK-X TagMeta -> Native FLAC VorbisComment tag propagation")

        untagged_flac = os.path.join(tmp, "untagged_out.flac")
        run([TAKC, "-d", "--backend=native", "--no-tags", "-overwrite", "-q", xtakx, untagged_flac])
        fi_uf = run([TAKC, "-fi", untagged_flac]).stdout.decode(errors="replace")
        check("Test Artist" not in fi_uf, "--no-tags suppresses metadata tag propagation cleanly")

        hyb_tak = os.path.join(tmp, "hyb_src.tak")
        run([TAKC, "-e", "-p2", "-lossy3", "-c", "-overwrite", "-q", w16, hyb_tak])
        hyb_to_takx = os.path.join(tmp, "hyb_restored.takx")
        hyb_to_wav = os.path.join(tmp, "hyb_restored.wav")
        check(run([TAKC, "-p2", "-overwrite", "-q", hyb_tak, hyb_to_takx]).returncode == 0 and
              run([TAKC, "-d", "-overwrite", "-q", hyb_to_takx, hyb_to_wav]).returncode == 0 and
              open(hyb_to_wav, "rb").read() == open(w16, "rb").read(),
              "Hybrid .tak + .takc -> lossless .takx -> 100% exact WAV")

        r_f64_guard = run([TAKC, "-overwrite", "-q", takx_f64, os.path.join(tmp, "guard_fail.tak")])
        check(r_f64_guard.returncode != 0, "Float64 .takx -> lossless .tak rejected cleanly without --pcm-bits")
        f64_to_tak24 = os.path.join(tmp, "f64_quant24.tak")
        check(run([TAKC, "--pcm-bits=24", "-p2", "-overwrite", "-q", takx_f64, f64_to_tak24]).returncode == 0 and
              verify_tak_stream(f64_to_tak24),
              "Float64 .takx -> 24-bit .tak via --pcm-bits=24")

        auto_flac = os.path.join(tmp, "base16.flac")
        if os.path.exists(auto_flac):
            os.remove(auto_flac)
        check(run([TAKC, "-d", "-f=flac", "-overwrite", "-q", base_takx]).returncode == 0 and os.path.exists(auto_flac),
              "-d -f=flac auto-generates .flac output path")

        seek_flac = os.path.join(tmp, "slice.flac")
        seek_wav = os.path.join(tmp, "slice_back.wav")
        r_sk = run([TAKC, "-d", "--backend=native", "--seek=10000:30000", "-overwrite", "-q", base_takx, seek_flac])
        r_sk2 = run([TAKC, "-e", "--backend=native", "-p0", "-overwrite", "-q", seek_flac, seek_flac + ".takx"])
        r_sk3 = run([TAKC, "-d", "-overwrite", "-q", seek_flac + ".takx", seek_wav])
        check(r_sk.returncode == 0 and r_sk2.returncode == 0 and r_sk3.returncode == 0 and
              read_wav_pcm(seek_wav) == pcm16[10000 * 4:30000 * 4],
              "O(1) --seek=10000:30000 directly from .takx into Native .flac")

        flac_bytes = open(nat_flac16, "rb").read()
        rp_e = run([TAKC, "-e", "-x", "-p1", "-", "-"], stdin_bytes=flac_bytes)
        rp_d = run([TAKC, "-d", "-f=flac", "--backend=native", "-", "-"], stdin_bytes=rp_e.stdout)
        piped_flac = os.path.join(tmp, "piped_out.flac")
        open(piped_flac, "wb").write(rp_d.stdout)
        piped_rt_tkx = os.path.join(tmp, "piped_rt.takx")
        piped_rt_wav = os.path.join(tmp, "piped_rt.wav")
        check(rp_e.returncode == 0 and rp_e.stdout[:4] == b"TKX2" and rp_d.returncode == 0 and
              rp_d.stdout[:4] == b"fLaC" and
              run([TAKC, "-e", "--backend=native", "-p0", "-overwrite", "-q", piped_flac, piped_rt_tkx]).returncode == 0 and
              run([TAKC, "-d", "-overwrite", "-q", piped_rt_tkx, piped_rt_wav]).returncode == 0 and
              read_wav_pcm(piped_rt_wav) == pcm16,
              "Foreign FLAC stdin -> TAK-X stdout -> Native FLAC stdout pipe 100% bit-exact")

    print(f"\nMULTI-FORMAT VERIFICATION SUMMARY: PASS={passed}, FAIL={failed}, SKIP={skipped}")
    print(f"SUMMARY [test_multiformat]: PASS={passed}, FAIL={failed}, SKIP={skipped}, TOTAL={passed + failed}"
          f" (ffmpeg={'yes' if HAS_FFMPEG else 'no'})")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
