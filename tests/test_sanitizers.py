#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Cross-platform ASan + UBSan verification & hostile fuzzing suite for TAK-X, TAK 2.3.3 & native codecs.

Uses Python standard library only (zero external Python package dependencies).
Covers:
  - TAK-X v2.1 (Int16/Float32/Float64, hybrid .takxc sequential & --seek)
  - TAK 2.3.3 compatible (.tak, .takc hybrid, APEv2 tags)
  - Native containers & codecs (WAV, RF64, AIFF, AIFC, Wave64, CAF, AU, IMA-ADPCM,
    MS-ADPCM, G.711, FLAC, QOA including full-scale square wave)
  - Targeted regression inputs for every Part A §1 memory-safety and hang defect
  - Structured container/length boundary mutants (0, 1, 0xFFFFFFFF, 2^64-k, rem+1)
  - CRC-repaired mutation fuzzing (.takx, .takxc, .tak with CRC-24 repair)
"""
import array
import math
import os
import random
import struct
import subprocess
import sys
import tempfile
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SAN_TAKC = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("TAKC_BIN", os.path.join(ROOT, "build_san", "bin", "takc"))

passed = 0
failed = 0


def check(cond: bool, label: str, detail: str = "") -> None:
    global passed, failed
    if cond:
        passed += 1
        print(f"  [PASS] {label}" + (f" ({detail})" if detail else ""))
    else:
        failed += 1
        print(f"  [FAIL] {label}" + (f" ({detail})" if detail else ""))


def run_san(args, stdin_bytes=None, timeout_sec=15):
    env = os.environ.copy()
    env["ASAN_OPTIONS"] = "detect_leaks=0:halt_on_error=1:abort_on_error=1"
    env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=1"
    try:
        r = subprocess.run([SAN_TAKC] + args, input=stdin_bytes, capture_output=True, env=env, timeout=timeout_sec)
    except subprocess.TimeoutExpired:
        return 124, True, f"TIMEOUT after {timeout_sec}s"
    err = r.stderr.decode(errors="replace")
    san_hit = ("AddressSanitizer" in err or "UndefinedBehaviorSanitizer" in err or
               "runtime error:" in err or "ERROR: AddressSanitizer" in err)
    return r.returncode, san_hit, err


def write_wav(path: str, pcm_bytes: bytes, sr: int, ch: int, bps: int, is_float: bool = False) -> None:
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
    with open(path, "wb") as f:
        f.write(struct.pack("<4sI4s", b"RIFF", 4 + 8 + fmt_sz + 8 + dlen, b"WAVE"))
        f.write(struct.pack("<4sI", b"fmt ", fmt_sz) + fmt_body)
        f.write(struct.pack("<4sI", b"data", dlen) + pcm_bytes)


def tak_crc24(data: bytes) -> int:
    crc = 0xCE04B7
    for b in data:
        crc ^= b << 16
        for _ in range(8):
            crc <<= 1
            if crc & 0x1000000:
                crc ^= 0x1864CFB
        crc &= 0xFFFFFF
    return crc


def fix_tak_crc24(blob: bytearray) -> bytes:
    """Repair TAK 2.3.3 metadata block CRC-24s so mutations reach deep parser logic."""
    if len(blob) < 8 or blob[:4] != b"tBaK":
        return bytes(blob)
    pos = 4
    while pos + 4 <= len(blob):
        btype = blob[pos] & 0x7F
        blen = blob[pos + 1] | (blob[pos + 2] << 8) | (blob[pos + 3] << 16)
        pos += 4
        if btype == 0:
            break
        if blen < 3 or pos + blen > len(blob):
            break
        c = tak_crc24(bytes(blob[pos : pos + blen - 3]))
        blob[pos + blen - 3] = c & 0xFF
        blob[pos + blen - 2] = (c >> 8) & 0xFF
        blob[pos + blen - 1] = (c >> 16) & 0xFF
        pos += blen
    return bytes(blob)


def fix_takx_crc(blob: bytearray) -> bytes:
    if len(blob) < 34 + 49:
        return bytes(blob)
    struct.pack_into("<I", blob, 30, zlib.crc32(blob[:30]) & 0xFFFFFFFF)
    off = 34
    while off < len(blob) - 49:
        ctype = blob[off]
        if ctype == 0xFF:
            break
        if off + 9 > len(blob):
            break
        plen = struct.unpack_from("<Q", blob, off + 1)[0]
        if off + 9 + plen + 4 > len(blob):
            break
        crc = zlib.crc32(blob[off : off + 9 + plen]) & 0xFFFFFFFF
        struct.pack_into("<I", blob, off + 9 + plen, crc)
        off += 9 + plen + 4
    if off + 49 == len(blob) and blob[off] == 0xFF:
        struct.pack_into("<I", blob, off + 41, zlib.crc32(blob[off : off + 41]) & 0xFFFFFFFF)
    return bytes(blob)


def fix_takxc_crc(blob: bytearray) -> bytes:
    if len(blob) < 62 + 65:
        return bytes(blob)
    struct.pack_into("<I", blob, 58, zlib.crc32(blob[:58]) & 0xFFFFFFFF)
    off = 62
    while off < len(blob) - 65:
        ctype = blob[off]
        if ctype == 0xFF:
            break
        if off + 9 > len(blob):
            break
        plen = struct.unpack_from("<Q", blob, off + 1)[0]
        if off + 9 + plen + 4 > len(blob):
            break
        crc = zlib.crc32(blob[off : off + 9 + plen]) & 0xFFFFFFFF
        struct.pack_into("<I", blob, off + 9 + plen, crc)
        off += 9 + plen + 4
    if off + 65 == len(blob) and blob[off] == 0xFF:
        struct.pack_into("<I", blob, off + 57, zlib.crc32(blob[off : off + 57]) & 0xFFFFFFFF)
    return bytes(blob)


def make_tkx2_chunk(ctype: int, payload: bytes) -> bytes:
    hdr = struct.pack("<BQ", ctype, len(payload))
    crc = zlib.crc32(hdr + payload) & 0xFFFFFFFF
    return hdr + payload + struct.pack("<I", crc)


def main() -> int:
    rng = random.Random(77)
    n = 12000
    a16 = array.array("h", [0]) * (n * 2)
    af32 = array.array("f", [0.0]) * (4096 * 2)
    af64 = array.array("d", [0.0]) * (4096 * 2)
    for i in range(n):
        ti = 2.0 * math.pi * i / 44100.0
        ls = 0.5 * math.sin(440.0 * ti) + 0.02 * rng.gauss(0.0, 1.0)
        rs = 0.4 * math.cos(660.0 * ti) + 0.02 * rng.gauss(0.0, 1.0)
        a16[i * 2] = max(-32768, min(32767, int(round(ls * 32767.0))))
        a16[i * 2 + 1] = max(-32768, min(32767, int(round(rs * 32767.0))))
        if i < 4096:
            af32[i * 2], af32[i * 2 + 1] = ls, rs
            af64[i * 2], af64[i * 2 + 1] = ls, rs
    if sys.byteorder != "little":
        a16.byteswap()
        af32.byteswap()
        af64.byteswap()
    pcm16 = a16.tobytes()
    raw_f32 = bytearray(af32.tobytes())
    struct.pack_into("<I", raw_f32, 8 * 8, 0x80000000)
    struct.pack_into("<I", raw_f32, 16 * 8 + 4, 0x7FC01234)
    raw_f64 = bytearray(af64.tobytes())
    struct.pack_into("<Q", raw_f64, 10 * 16, 0x8000000000000000)
    struct.pack_into("<Q", raw_f64, 20 * 16 + 8, 0x7FF8DEAD12345678)
    struct.pack_into("<Q", raw_f64, 30 * 16, 0x7FF0000000000000)

    with tempfile.TemporaryDirectory() as tmp:
        w16 = os.path.join(tmp, "s16.wav")
        wf32 = os.path.join(tmp, "f32.wav")
        wf64 = os.path.join(tmp, "f64.wav")
        write_wav(w16, pcm16, 44100, 2, 16)
        write_wav(wf32, bytes(raw_f32), 44100, 2, 32, is_float=True)
        write_wav(wf64, bytes(raw_f64), 44100, 2, 64, is_float=True)

        # Full-scale square wave for QOA encode signed-overflow verification (App3-E11)
        sq = array.array("h", [32767 if ((i // 2) % 2 == 0) else -32768 for i in range(4096 * 2)])
        if sys.byteorder != "little":
            sq.byteswap()
        w_sq = os.path.join(tmp, "square_fullscale.wav")
        write_wav(w_sq, sq.tobytes(), 44100, 2, 16)

        print("=== 1. ASan+UBSan TAK-X v2.1, TAK 2.3.3 Compat & Hybrid Edge Cases ===")
        tkx_p = os.path.join(tmp, "s16.takx")
        tkx_p3 = os.path.join(tmp, "s16_p3.takx")
        tkx_hyb = os.path.join(tmp, "hyb.takx")
        tkx_f32 = os.path.join(tmp, "f32.takx")
        tkx_f64 = os.path.join(tmp, "f64.takx")
        tak_compat = os.path.join(tmp, "compat_p2.tak")
        tak_hyb = os.path.join(tmp, "compat_hyb.tak")
        tak_tagged = os.path.join(tmp, "compat_ape.tak")

        a_clip = array.array("h", [0]) * (10000 * 2)
        for i in range(10000):
            ti = 2.0 * math.pi * i / 44100.0
            ls = 1.4 * (0.7 * math.sin(330.0 * ti) + 0.4 * math.sin(770.0 * ti))
            rs = 0.85 * ls + 0.3 * math.cos(550.0 * ti)
            a_clip[i * 2] = max(-32768, min(32767, int(round(ls * 32767.0))))
            a_clip[i * 2 + 1] = max(-32768, min(32767, int(round(rs * 32767.0))))
        if sys.byteorder != "little":
            a_clip.byteswap()
        w_clip = os.path.join(tmp, "clip16.wav")
        write_wav(w_clip, a_clip.tobytes(), 44100, 2, 16)
        tkx_clip = os.path.join(tmp, "clip16.takx")

        for lbl, args in [
            ("TAK-X v2.1 Int16 -p2 encode", ["-e", "-x", "-p2", "-tt", "ARTIST=San", "-overwrite", "-q", w16, tkx_p]),
            ("TAK-X v2.1 Int16 -t -md5 verify (auto)", ["-t", "-md5", "-q", tkx_p]),
            ("TAK-X v2.1 Int16 -t -tn1 verify (1-thr)", ["-t", "-md5", "-tn1", "-q", tkx_p]),
            ("TAK-X v2.1 Int16 -p3 encode (Huber+Q15)", ["-e", "-x", "-p3", "-overwrite", "-q", w16, tkx_p3]),
            ("TAK-X v2.1 Int16 -p3 -t verify", ["-t", "-md5", "-q", tkx_p3]),
            ("TAK-X v2.1 Clipped RangeClamp -p2 encode", ["-e", "-x", "-p2", "-overwrite", "-q", w_clip, tkx_clip]),
            ("TAK-X v2.1 Clipped RangeClamp decode", ["-d", "-md5", "-overwrite", "-q", tkx_clip, os.path.join(tmp, "clip_d.wav")]),
            ("TAK 2.3.3 Compat -p2 encode", ["-e", "-tak", "-p2", "-md5", "-st", "-overwrite", "-q", w16, tak_compat]),
            ("TAK 2.3.3 Compat -p2 parallel decode", ["-d", "-md5", "-overwrite", "-q", tak_compat, os.path.join(tmp, "compat_d.wav")]),
            ("TAK 2.3.3 Compat Hybrid -lossy3 -c", ["-e", "-tak", "-p2", "-lossy3", "-c", "-overwrite", "-q", w16, tak_hyb]),
            ("TAK 2.3.3 Compat APEv2 tagged", ["-e", "-tak", "-p1", "-tt", "ARTIST=SanAPE", "-overwrite", "-q", w16, tak_tagged]),
            ("TAK-X O(1) --seek", ["-d", "--seek=1000:5000", "-overwrite", "-q", tkx_p, os.path.join(tmp, "sk.wav")]),
            ("TAK-X Float32 IEEE torture encode", ["-e", "-x", "-p2", "-overwrite", "-q", wf32, tkx_f32]),
            ("TAK-X Float32 verify", ["-t", "-md5", "-q", tkx_f32]),
            ("TAK-X Float64 IEEE torture encode", ["-e", "-x", "-p2", "-overwrite", "-q", wf64, tkx_f64]),
            ("TAK-X Float64 verify", ["-t", "-md5", "-q", tkx_f64]),
            ("TAK-X Hybrid -lossy3 -c encode", ["-e", "-x", "-p2", "-lossy3", "-c", "-overwrite", "-q", w16, tkx_hyb]),
            ("TAK-X Hybrid restore", ["-d", "-md5", "-overwrite", "-q", tkx_hyb, os.path.join(tmp, "hyb.wav")]),
            ("TAK-X Hybrid --seek", ["-d", "--seek=500:4000", "-overwrite", "-q", tkx_hyb, os.path.join(tmp, "hyb_sk.wav")]),
            ("QOA full-scale square wave encode (App3-E11)", ["-e", "-x", "-p0", "-overwrite", "-q", w_sq, os.path.join(tmp, "sq.takx")]),
            ("QOA full-scale square wave write", ["-d", "--backend=native", "-overwrite", "-q", os.path.join(tmp, "sq.takx"), os.path.join(tmp, "sq.qoa")]),
        ]:
            rc, sh, err = run_san(args)
            check(rc == 0 and not sh, lbl, err[:160] if sh else "")

        # Verify decoded QOA full-scale square wave PCM (App3-E11)
        sq_dec_wav = os.path.join(tmp, "sq_qoa_dec.wav")
        rc_sqd, sh_sqd, err_sqd = run_san(["-e", "--backend=native", "-p0", "-overwrite", "-q", os.path.join(tmp, "sq.qoa"), os.path.join(tmp, "sq_qoa.takx")])
        rc_sqw, sh_sqw, err_sqw = run_san(["-d", "-overwrite", "-q", os.path.join(tmp, "sq_qoa.takx"), sq_dec_wav])
        sq_ok = rc_sqd == 0 and rc_sqw == 0 and not sh_sqd and not sh_sqw and os.path.isfile(sq_dec_wav)
        if sq_ok:
            sq_pcm = array.array("h")
            sq_pcm.frombytes(open(sq_dec_wav, "rb").read()[44:])
            if sys.byteorder != "little":
                sq_pcm.byteswap()
            sq_ok = (len(sq_pcm) == len(sq) and max(abs(x) for x in sq_pcm) > 20000 and
                     sum(1 for a, b in zip(sq, sq_pcm) if (a > 0) == (b > 0)) > len(sq_pcm) * 0.95)
        check(sq_ok, "QOA full-scale square wave decoded PCM polarity & amplitude verified (App3-E11)", err_sqd[:120] + err_sqw[:120])

        print("=== 2. ASan+UBSan Native Multi-Format Roundtrips & .tak <-> .takx ===")
        tak_p = os.path.join(tmp, "cross.tak")
        rc, sh, err = run_san(["-p2", "-overwrite", "-q", tkx_p, tak_p])
        check(rc == 0 and not sh, ".takx -> .tak cross-transcode", err[:160] if sh else "")

        seed_files = {"takx": open(tkx_p, "rb").read()}
        for ext, extra in [
            (".flac", []), (".qoa", []), (".aiff", []), (".aifc", ["-oc=fl32"]),
            (".w64", []), (".caf", []), (".au", []), (".wav", ["-oc=adpcm"]),
            (".wav", ["-oc=ulaw"]), (".raw", ["--raw=44100:2:s16be"]),
        ]:
            out_f = os.path.join(tmp, f"fmt_{len(seed_files)}{ext}")
            back_tx = out_f + ".takx"
            rc1, sh1, e1 = run_san(["-d", "--backend=native", "-overwrite", "-q"] + extra + [tkx_p, out_f])
            enc_ex = ["--raw=44100:2:s16be"] if ext == ".raw" else []
            rc2, sh2, e2 = run_san(["-e", "--backend=native", "-p1", "-overwrite", "-q"] + enc_ex + [out_f, back_tx])
            check(rc1 == 0 and rc2 == 0 and not sh1 and not sh2, f"Native {ext} {extra} roundtrip")
            if os.path.exists(out_f) and ext != ".raw":
                seed_files[f"{ext}_{len(seed_files)}"] = open(out_f, "rb").read()

        print("=== 3. Targeted Part A §1 Regression Inputs (No ASan/UBSan/Hang) ===")
        reg_hits = 0
        # 3a. IMA-ADPCM 64 channels stack-overflow regression (App3-B1)
        ima64 = bytearray()
        ima64 += struct.pack("<4sI4s", b"RIFF", 4 + 28 + 8 + 256, b"WAVE")
        ima64 += struct.pack("<4sIHHIIHHH", b"fmt ", 20, 0x11, 64, 44100, 44100, 256, 4, 2) + struct.pack("<H", 1)
        ima64 += struct.pack("<4sI", b"data", 256) + bytes(256)
        # 3b. RF64 ds64 data size exceeding file size (App3-B2)
        rf64_ovf = bytearray()
        rf64_ovf += struct.pack("<4sI4s", b"RF64", 0xFFFFFFFF, b"WAVE")
        rf64_ovf += struct.pack("<4sIQQQI", b"ds64", 28, 99999999, 99999999, 1000, 0)
        rf64_ovf += struct.pack("<4sIHHIIHH", b"fmt ", 16, 1, 2, 44100, 176400, 4, 16)
        rf64_ovf += struct.pack("<4sI", b"data", 0xFFFFFFFF) + bytes(16)
        # 3c. G.711 zero-channel WAV div-by-zero regression (App3-B4)
        ulaw0 = bytearray()
        ulaw0 += struct.pack("<4sI4s", b"RIFF", 4 + 24 + 8 + 16, b"WAVE")
        ulaw0 += struct.pack("<4sIHHIIHH", b"fmt ", 16, 7, 0, 8000, 0, 1, 8)
        ulaw0 += struct.pack("<4sI", b"data", 16) + bytes(16)
        # 3d. MS-ADPCM crafted WAV seed (App3-E1)
        ms_adpcm = bytearray()
        ms_adpcm += struct.pack("<4sI4s", b"RIFF", 4 + 58 + 8 + 128, b"WAVE")
        ms_adpcm += struct.pack("<4sIHHIIHHHH", b"fmt ", 50, 2, 1, 22050, 11025, 128, 4, 32, 244)
        ms_adpcm += struct.pack("<H", 7) + bytes(28)
        ms_adpcm += struct.pack("<4sI", b"data", 128) + bytes(128)
        # 3e. AIFF SSND 32-bit offset wrap regression
        aiff_wrap = bytearray(b"FORM\x00\x00\x00\x38AIFF")
        aiff_wrap += struct.pack(">4sIHHIH", b"COMM", 18, 1, 10, 16, 0x400E) + struct.pack(">Q", 0xAC44000000000000)
        aiff_wrap += struct.pack(">4sIII", b"SSND", 12, 0xFFFFFFFC, 0) + b"\x00\x00\x00\x00"
        # 3f. Wave64 infinite-loop wrap + unknown tag regression (App3-B3)
        w64_riff = b"\x72\x69\x66\x66\x2E\x91\xCF\x11\xA5\xD6\x28\xDB\x04\xC1\x00\x00"
        w64_wave = b"\x77\x61\x76\x65\xF3\xAC\xD3\x11\x8C\xD1\x00\xC0\x4F\x8E\xDB\x8A"
        w64_fmt = b"\x66\x6D\x74\x20\xF3\xAC\xD3\x11\x8C\xD1\x00\xC0\x4F\x8E\xDB\x8A"
        w64_bad = w64_riff + struct.pack("<Q", 96) + w64_wave + w64_fmt + struct.pack("<Q", 0xFFFFFFFFFFFFFFF9) + bytes(16)
        # 3g. FLAC total_samples = 2^36 - 1 unbounded reserve regression (App3-B5)
        flac_big = bytearray(b"fLaC\x80\x00\x00\x22")
        flac_big += struct.pack(">HH", 4096, 4096) + b"\x00\x00\x10\x00\x00\x10"
        # 20-bit sr=44100, 3-bit ch-1=0, 5-bit bps-1=15, 36-bit total_samples = (1<<36)-1
        sr_ch_bps_ts = (44100 << 44) | (0 << 41) | (15 << 36) | ((1 << 36) - 1)
        flac_big += struct.pack(">Q", sr_ch_bps_ts) + bytes(16)

        for rname, ext, rbytes in [
            ("ima64", ".wav", bytes(ima64)),
            ("rf64_ovf", ".wav", bytes(rf64_ovf)),
            ("ulaw0", ".wav", bytes(ulaw0)),
            ("ms_adpcm", ".wav", bytes(ms_adpcm)),
            ("aiff_wrap", ".aiff", bytes(aiff_wrap)),
            ("w64_loop", ".w64", bytes(w64_bad)),
            ("flac_big", ".flac", bytes(flac_big)),
        ]:
            rp = os.path.join(tmp, f"reg_{rname}{ext}")
            open(rp, "wb").write(rbytes)
            _, sh, err = run_san(["-e", "--backend=native", "-p0", "-overwrite", "-q", rp, rp + ".takx"])
            if sh:
                reg_hits += 1
                print("  [SAN HIT] reg", rname, err[:240])

        # 3h. Sidecar --seek skip 0xFFFFFFFFFFFFFFF3 no-hang regression (App2-B2)
        hyb_corr_bytes = open(tkx_hyb + "c", "rb").read()
        evil_corr = hyb_corr_bytes[:62] + struct.pack("<BQ", 0x01, 0xFFFFFFFFFFFFFFF3) + bytes(32)
        evil_corr_p = os.path.join(tmp, "evil_seek_skip.takxc")
        open(evil_corr_p, "wb").write(evil_corr)
        rc_sk, sh_sk, err_sk = run_san(["-d", "--seek=0:16", f"-c={evil_corr_p}", "-overwrite", "-q", tkx_hyb, os.path.join(tmp, "evil_sk.wav")], timeout_sec=5)
        if sh_sk or rc_sk == 0:
            reg_hits += 1
            print("  [SAN HIT] evil_seek_skip", rc_sk, err_sk[:240])
        check(reg_hits == 0, "Part A §1 targeted regression inputs clean under ASan/UBSan", f"hits={reg_hits}")

        print("=== 4. ASan+UBSan Hostile Truncation, Structured Length & CRC-Bypassed Fuzzing ===")
        py_rng = random.Random(2026)
        san_hits = 0
        trials = 0

        # 4a. TAK-X main streams (Int16, p3, clip, Float32, Float64)
        base_tkx = bytearray(seed_files["takx"])
        base_tkx_p3 = bytearray(open(tkx_p3, "rb").read())
        base_tkx_clip = bytearray(open(tkx_clip, "rb").read())
        base_tkx_f32 = bytearray(open(tkx_f32, "rb").read())
        base_tkx_f64 = bytearray(open(tkx_f64, "rb").read())
        for seed_name, seed_blob, n_mut in [
            ("v21_p2", base_tkx, 40),
            ("v21_p3", base_tkx_p3, 25),
            ("v21_clip", base_tkx_clip, 25),
            ("v21_f32", base_tkx_f32, 20),
            ("v21_f64", base_tkx_f64, 20),
        ]:
            for m in range(n_mut):
                mut = bytearray(seed_blob)
                for _ in range(py_rng.randint(1, 6)):
                    idx = py_rng.randrange(34, max(35, len(mut) - 49))
                    mut[idx] ^= (1 << py_rng.randrange(8))
                p_bad = os.path.join(tmp, f"fuzz_{seed_name}_{m}.takx")
                open(p_bad, "wb").write(fix_takx_crc(mut))
                _, sh, err = run_san(["-t", "-q", p_bad])
                trials += 1
                if sh:
                    san_hits += 1
                    print("  [SAN HIT]", seed_name, "mut", m, err[:240])

        # 4b. Structured length boundary mutants on .takx WaveMeta AND AudioFrame chunk lengths
        af_off = 34
        while af_off + 13 <= len(base_tkx) and base_tkx[af_off] != 0x10 and base_tkx[af_off] != 0xFF:
            plen_tmp = struct.unpack_from("<Q", base_tkx, af_off + 1)[0]
            af_off += 13 + plen_tmp
        len_offsets = [35]
        if af_off + 13 <= len(base_tkx) and base_tkx[af_off] == 0x10:
            len_offsets.append(af_off + 1)
        for loff in len_offsets:
            for bad_len in (0, 1, 0xFFFFFFFF, (1 << 64) - 1, (1 << 64) - 16, len(base_tkx) + 1):
                mut = bytearray(base_tkx)
                struct.pack_into("<Q", mut, loff, bad_len)
                p_bad = os.path.join(tmp, f"struct_len_{trials}.takx")
                open(p_bad, "wb").write(mut)
                _, sh, err = run_san(["-t", "-q", p_bad])
                trials += 1
                if sh:
                    san_hits += 1
                    print("  [SAN HIT] struct_len", loff, bad_len, err[:240])

        # 4c. Hybrid .takxc mutations (sequential AND --seek)
        for m in range(20):
            mut = bytearray(hyb_corr_bytes)
            for _ in range(py_rng.randint(1, 5)):
                idx = py_rng.randrange(62, max(63, len(mut) - 65))
                mut[idx] ^= (1 << py_rng.randrange(8))
            p_mc = os.path.join(tmp, f"fuzz_corr_{m}.takxc")
            open(p_mc, "wb").write(fix_takxc_crc(mut))
            for extra_args in (["-t", f"-c={p_mc}", "-q", tkx_hyb],
                               ["-d", "--seek=100:600", f"-c={p_mc}", "-overwrite", "-q", tkx_hyb, os.path.join(tmp, f"csk_{m}.wav")]):
                _, sh, err = run_san(extra_args)
                trials += 1
                if sh:
                    san_hits += 1
                    print("  [SAN HIT] takxc", m, extra_args[:2], err[:240])

        # 4d. TAK 2.3.3 (.tak, .takc, APEv2-tagged .tak) mutations with CRC-24 repair
        for tname, tpath in [("compat", tak_compat), ("hyb_tak", tak_hyb), ("ape_tak", tak_tagged)]:
            tblob = open(tpath, "rb").read()
            for m in range(15):
                mut = bytearray(tblob)
                for _ in range(py_rng.randint(1, 5)):
                    idx = py_rng.randrange(4, len(mut))
                    mut[idx] ^= (1 << py_rng.randrange(8))
                p_mt = os.path.join(tmp, f"fuzz_{tname}_{m}.tak")
                open(p_mt, "wb").write(fix_tak_crc24(mut))
                _, sh, err = run_san(["-t", "-q", p_mt])
                trials += 1
                if sh:
                    san_hits += 1
                    print("  [SAN HIT] tak", tname, m, err[:240])

        # 4d2. TAK 2.3.3 hybrid .takc correction file mutations (App2-E7)
        takc_corr_path = tak_hyb + "c"
        if os.path.isfile(takc_corr_path):
            tc_blob = open(takc_corr_path, "rb").read()
            for m in range(10):
                mut = bytearray(tc_blob)
                for _ in range(py_rng.randint(1, 5)):
                    idx = py_rng.randrange(0, len(mut))
                    mut[idx] ^= (1 << py_rng.randrange(8))
                p_mtc = os.path.join(tmp, f"fuzz_hyb_corr_{m}.takc")
                open(p_mtc, "wb").write(mut)
                _, sh, err = run_san(["-t", f"-c={p_mtc}", "-q", tak_hyb])
                trials += 1
                if sh:
                    san_hits += 1
                    print("  [SAN HIT] takc", m, err[:240])

        # 4e. Native I/O container truncation & mutation fuzzing
        for key, blob in seed_files.items():
            if key == "takx":
                continue
            ext = "." + key.split("_")[0].lstrip(".")
            for cut in (0, 1, 4, 11, 17, 35, len(blob) // 3):
                if cut >= len(blob):
                    continue
                p_bad = os.path.join(tmp, f"trunc_{trials}{ext}")
                open(p_bad, "wb").write(blob[:cut])
                _, sh, err = run_san(["-e", "--backend=native", "-p0", "-overwrite", "-q", p_bad, p_bad + ".takx"])
                trials += 1
                if sh:
                    san_hits += 1
                    print("  [SAN HIT]", key, "cut", cut, err[:240])
            for m in range(4):
                mut = bytearray(blob)
                for _ in range(8):
                    idx = py_rng.randrange(len(mut))
                    mut[idx] ^= (1 << py_rng.randrange(8))
                p_mut = os.path.join(tmp, f"mut_{trials}{ext}")
                open(p_mut, "wb").write(mut)
                _, sh, err = run_san(["-e", "--backend=native", "-p0", "-overwrite", "-q", p_mut, p_mut + ".takx"])
                trials += 1
                if sh:
                    san_hits += 1
                    print("  [SAN HIT]", key, "mut", m, err[:240])

        check(san_hits == 0, f"Hostile fuzzing across TAK-X, TAK 2.3.3, sidecars & native parsers ({trials} streams)", f"san_hits={san_hits}")

    print(f"\nSANITIZER SUMMARY: PASS={passed}, FAIL={failed}")
    print(f"SUMMARY [test_sanitizers]: PASS={passed}, FAIL={failed}, TOTAL={passed + failed} (fuzz_streams={trials})")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
