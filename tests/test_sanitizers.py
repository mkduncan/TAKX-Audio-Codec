#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Cross-platform ASan + UBSan verification & hostile fuzzing suite for TAK-X & native codecs.
Uses Python standard library only (zero external Python package dependencies)."""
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
        crc = zlib.crc32(blob[off:off + 9 + plen]) & 0xFFFFFFFF
        struct.pack_into("<I", blob, off + 9 + plen, crc)
        off += 9 + plen + 4
    if off + 49 == len(blob) and blob[off] == 0xFF:
        struct.pack_into("<I", blob, off + 41, zlib.crc32(blob[off:off + 41]) & 0xFFFFFFFF)
    return bytes(blob)


def main() -> int:
    rng = random.Random(77)
    n = 12000
    a16 = array.array("h", [0]) * (n * 2)
    af64 = array.array("d", [0.0]) * (4096 * 2)
    for i in range(n):
        ti = 2.0 * math.pi * i / 44100.0
        ls = 0.5 * math.sin(440.0 * ti) + 0.02 * rng.gauss(0.0, 1.0)
        rs = 0.4 * math.cos(660.0 * ti) + 0.02 * rng.gauss(0.0, 1.0)
        a16[i * 2] = max(-32768, min(32767, int(round(ls * 32767.0))))
        a16[i * 2 + 1] = max(-32768, min(32767, int(round(rs * 32767.0))))
        if i < 4096:
            af64[i * 2], af64[i * 2 + 1] = ls, rs
    if sys.byteorder != "little":
        a16.byteswap()
        af64.byteswap()
    pcm16 = a16.tobytes()
    raw_f64 = bytearray(af64.tobytes())
    struct.pack_into("<Q", raw_f64, 10 * 16, 0x8000000000000000)
    struct.pack_into("<Q", raw_f64, 20 * 16 + 8, 0x7FF8DEAD12345678)
    struct.pack_into("<Q", raw_f64, 30 * 16, 0x7FF0000000000000)

    with tempfile.TemporaryDirectory() as tmp:
        w16 = os.path.join(tmp, "s16.wav")
        wf64 = os.path.join(tmp, "f64.wav")
        write_wav(w16, pcm16, 44100, 2, 16)
        write_wav(wf64, bytes(raw_f64), 44100, 2, 64, is_float=True)

        print("=== 1. ASan+UBSan TAK-X v2.1, TAK 2.3.3 Compat & Hybrid Edge Cases ===")
        tkx_p = os.path.join(tmp, "s16.takx")
        tkx_p3 = os.path.join(tmp, "s16_p3.takx")
        tkx_hyb = os.path.join(tmp, "hyb.takx")
        tkx_f64 = os.path.join(tmp, "f64.takx")
        tak_compat = os.path.join(tmp, "compat_p2.tak")
        # Also build a hard-clipped stereo track to exercise v2.1 RangeClamp + Huber-NLMS + Direct Q15 under ASan+UBSan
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
            ("TAK 2.3.3 Compat -p2 encode (prewhiten+CovIRLS)", ["-e", "-tak", "-p2", "-md5", "-overwrite", "-q", w16, tak_compat]),
            ("TAK 2.3.3 Compat -p2 parallel decode", ["-d", "-md5", "-overwrite", "-q", tak_compat, os.path.join(tmp, "compat_d.wav")]),
            ("TAK-X O(1) --seek", ["-d", "--seek=1000:5000", "-overwrite", "-q", tkx_p, os.path.join(tmp, "sk.wav")]),
            ("TAK-X Float64 IEEE torture encode", ["-e", "-x", "-p2", "-overwrite", "-q", wf64, tkx_f64]),
            ("TAK-X Float64 verify", ["-t", "-md5", "-q", tkx_f64]),
            ("TAK-X Hybrid -lossy3 -c encode", ["-e", "-x", "-p2", "-lossy3", "-c", "-overwrite", "-q", w16, tkx_hyb]),
            ("TAK-X Hybrid restore", ["-d", "-md5", "-overwrite", "-q", tkx_hyb, os.path.join(tmp, "hyb.wav")]),
        ]:
            rc, sh, err = run_san(args)
            check(rc == 0 and not sh, lbl, err[:160] if sh else "")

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

        print("=== 3. ASan+UBSan Hostile Truncation & CRC-Bypassed Mutation Fuzzing ===")
        py_rng = random.Random(2026)
        san_hits = 0
        trials = 0

        base_tkx = bytearray(seed_files["takx"])
        base_tkx_p3 = bytearray(open(tkx_p3, "rb").read())
        base_tkx_clip = bytearray(open(tkx_clip, "rb").read())
        for seed_name, seed_blob, n_mut in [("v21_p2", base_tkx, 40), ("v21_p3", base_tkx_p3, 25), ("v21_clip", base_tkx_clip, 25)]:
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

        check(san_hits == 0, f"Hostile fuzzing across TAK-X & native parsers ({trials} streams)", f"san_hits={san_hits}")

    print(f"\nSANITIZER SUMMARY: PASS={passed}, FAIL={failed}")
    print(f"SUMMARY [test_sanitizers]: PASS={passed}, FAIL={failed}, TOTAL={passed + failed} (fuzz_streams={trials})")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
