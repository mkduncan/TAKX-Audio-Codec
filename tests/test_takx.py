#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Comprehensive correctness & edge-case verification suite for TAK-X (.takx).
Uses Python standard library only (zero external Python package dependencies)."""
import array
import hashlib
import math
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if os.path.join(ROOT, "tests") not in sys.path:
    sys.path.insert(0, os.path.join(ROOT, "tests"))
import reference_decoder as ref_dec


def resolve_takc():
    env_bin = os.environ.get("TAKC_BIN")
    if env_bin and os.path.exists(env_bin):
        return env_bin
    for rel in ("build/bin/takc.exe", "build/bin/Release/takc.exe", "build/bin/takc", "takc.exe", "takc"):
        p = os.path.join(ROOT, rel)
        if os.path.exists(p):
            return p
    return os.path.join(ROOT, "build", "bin", "takc")


TAKC = sys.argv[1] if len(sys.argv) > 1 else resolve_takc()

passed = 0
failed = 0


def check(cond, label, detail=""):
    global passed, failed
    if cond:
        passed += 1
        print(f"  [PASS] {label}" + (f" ({detail})" if detail else ""))
    else:
        failed += 1
        print(f"  [FAIL] {label}" + (f" ({detail})" if detail else ""))


def run(args, stdin_bytes=None, env=None):
    return subprocess.run(args, input=stdin_bytes, capture_output=True, env=env)


def ref_takc_cmd(path):
    if not path or not os.path.exists(path):
        return None
    if os.name == "nt":
        return [path]
    if path.lower().endswith(".exe"):
        return ["wine", path] if shutil.which("wine") else None
    return [path]


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def write_wav(path, pcm_bytes, sr, ch, bps, is_float=False, tail=b"", rf64=False, channel_mask=0):
    ba = ch * (bps // 8)
    br = sr * ba
    extensible = (ch > 2 or channel_mask != 0)
    fmt_sz = 40 if extensible else 16
    if extensible:
        guid = (b"\x03\x00\x00\x00\x00\x00\x10\x00\x80\x00\x00\xAA\x00\x38\x9B\x71"
                if is_float else
                b"\x01\x00\x00\x00\x00\x00\x10\x00\x80\x00\x00\xAA\x00\x38\x9B\x71")
        fmt_body = struct.pack("<HHIIHHHHI", 0xFFFE, ch, sr, br, ba, bps, 22, bps, channel_mask) + guid
    else:
        fmt_body = struct.pack("<HHIIHH", 3 if is_float else 1, ch, sr, br, ba, bps)

    data_len = len(pcm_bytes)
    pad = b"\x00" if (data_len & 1) else b""
    ds64_chunk = b""
    if rf64:
        riff_sz = 4 + 36 + (8 + fmt_sz) + (8 + data_len + len(pad)) + len(tail)
        sample_cnt = data_len // ba if ba else 0
        ds64_chunk = b"ds64" + struct.pack("<IQQQI", 28, riff_sz, data_len, sample_cnt, 0)
        hdr = struct.pack("<4sI4s", b"RF64", 0xFFFFFFFF, b"WAVE") + ds64_chunk
        hdr += struct.pack("<4sI", b"fmt ", fmt_sz) + fmt_body
        hdr += struct.pack("<4sI", b"data", 0xFFFFFFFF)
    else:
        riff_sz = 4 + (8 + fmt_sz) + (8 + data_len + len(pad)) + len(tail)
        hdr = struct.pack("<4sI4s", b"RIFF", riff_sz, b"WAVE")
        hdr += struct.pack("<4sI", b"fmt ", fmt_sz) + fmt_body
        hdr += struct.pack("<4sI", b"data", data_len)

    with open(path, "wb") as f:
        f.write(hdr)
        f.write(pcm_bytes)
        f.write(pad)
        f.write(tail)


def read_wav_pcm(path):
    with open(path, "rb") as f:
        data = f.read()
    pos = 12
    ds64_data_sz = None
    while pos + 8 <= len(data):
        cid = data[pos:pos + 4]
        csz = struct.unpack_from("<I", data, pos + 4)[0]
        pos += 8
        if cid == b"ds64" and csz >= 16:
            ds64_data_sz = struct.unpack_from("<Q", data, pos + 8)[0]
        if cid == b"data":
            if csz == 0xFFFFFFFF and ds64_data_sz is not None:
                csz = ds64_data_sz
            return data[pos:pos + csz]
        pos += csz + (csz & 1)
    return b""


def clamp_int(v, lo, hi):
    return lo if v < lo else (hi if v > hi else v)


def pack_i16_interleaved(ch_lists):
    n = len(ch_lists[0])
    ch = len(ch_lists)
    arr = array.array("h", [0]) * (n * ch)
    for c, vals in enumerate(ch_lists):
        for i in range(n):
            v = int(round(vals[i]))
            arr[i * ch + c] = -32768 if v < -32768 else (32767 if v > 32767 else v)
    if sys.byteorder != "little":
        arr.byteswap()
    return arr.tobytes()


def pack_i32_interleaved(ch_lists):
    n = len(ch_lists[0])
    ch = len(ch_lists)
    arr = array.array("i", [0]) * (n * ch)
    for c, vals in enumerate(ch_lists):
        for i in range(n):
            arr[i * ch + c] = vals[i]
    if sys.byteorder != "little":
        arr.byteswap()
    return arr.tobytes()


def pack_u32_interleaved(ch_lists):
    n = len(ch_lists[0])
    ch = len(ch_lists)
    arr = array.array("I", [0]) * (n * ch)
    for c, vals in enumerate(ch_lists):
        for i in range(n):
            arr[i * ch + c] = vals[i]
    if sys.byteorder != "little":
        arr.byteswap()
    return arr.tobytes()


def pack_u64_interleaved(ch_lists):
    n = len(ch_lists[0])
    ch = len(ch_lists)
    arr = array.array("Q", [0]) * (n * ch)
    for c, vals in enumerate(ch_lists):
        for i in range(n):
            arr[i * ch + c] = vals[i]
    if sys.byteorder != "little":
        arr.byteswap()
    return arr.tobytes()


def pack_f32_interleaved(ch_lists):
    n = len(ch_lists[0])
    ch = len(ch_lists)
    arr = array.array("f", [0.0]) * (n * ch)
    for c, vals in enumerate(ch_lists):
        for i in range(n):
            arr[i * ch + c] = vals[i]
    if sys.byteorder != "little":
        arr.byteswap()
    return arr.tobytes()


def pack_f64_interleaved(ch_lists):
    n = len(ch_lists[0])
    ch = len(ch_lists)
    arr = array.array("d", [0.0]) * (n * ch)
    for c, vals in enumerate(ch_lists):
        for i in range(n):
            arr[i * ch + c] = vals[i]
    if sys.byteorder != "little":
        arr.byteswap()
    return arr.tobytes()


def make_music_stereo(sr=44100, dur=3.0):
    n = int(sr * dur)
    f0 = 130.81  # C3 (~337-sample pitch period -> exercises LTP!)
    two_pi_sr = 2.0 * math.pi / sr
    s = [0.0] * n
    harm_f = [(0.5 / h, two_pi_sr * f0 * h, 0.3 * h) for h in range(1, 10)]
    for i in range(n):
        acc = 0.0
        for amp, w, ph in harm_f:
            acc += amp * math.sin(w * i + ph)
        s[i] = acc
    for t0 in (1.2, 2.1):
        idx = int(t0 * sr)
        rng_b = random.Random(int(t0 * 100))
        dlen = min(4000, n - idx)
        for d in range(dlen):
            s[idx + d] += 0.6 * math.exp(-d / 500.0) * rng_b.gauss(0.0, 1.0)
    rng = random.Random(42)
    w220 = two_pi_sr * 220.0
    L = [0.0] * n
    R = [0.0] * n
    for i in range(n):
        lv = 0.65 * s[i] + 0.002 * rng.gauss(0.0, 1.0)
        rv = (0.62 * s[i - 3] + 0.12 * math.sin(w220 * i) if i >= 3 else 0.0) + 0.002 * rng.gauss(0.0, 1.0)
        L[i] = -0.99 if lv < -0.99 else (0.99 if lv > 0.99 else lv)
        R[i] = -0.99 if rv < -0.99 else (0.99 if rv > 0.99 else rv)
    return L, R


def roundtrip_exact(tmp, name, wav_path, extra_enc_args=None):
    takx_path = os.path.join(tmp, f"{name}.takx")
    dec_path = os.path.join(tmp, f"{name}_dec.wav")
    enc_cmd = [TAKC, "-e", "-overwrite", "-q"] + (extra_enc_args or []) + [wav_path, takx_path]
    r1 = run(enc_cmd)
    if r1.returncode != 0:
        check(False, f"{name} encode", r1.stderr.decode(errors="replace").strip())
        return None
    r2 = run([TAKC, "-t", "-q", takx_path])
    if r2.returncode != 0:
        check(False, f"{name} -t verify", r2.stderr.decode(errors="replace").strip())
        return None
    r3 = run([TAKC, "-d", "-overwrite", "-q", takx_path, dec_path])
    if r3.returncode != 0:
        check(False, f"{name} decode", r3.stderr.decode(errors="replace").strip())
        return None
    same = (sha256_file(wav_path) == sha256_file(dec_path))
    orig_sz = os.path.getsize(wav_path)
    comp_sz = os.path.getsize(takx_path)
    pct = 100.0 * comp_sz / max(1, orig_sz)
    check(same, f"{name} whole-file SHA-256 exact roundtrip", f"{comp_sz}/{orig_sz} B = {pct:.2f}%")
    return takx_path


def main():
    with tempfile.TemporaryDirectory() as tmp:
        print("=== 1. Format Matrix (Int8/16/24/32, Float32/64, Multichannel, RF64, Edge Cases) ===")

        p_8_1 = os.path.join(tmp, "int8_1samp.wav")
        write_wav(p_8_1, bytes([200]), 8000, 1, 8)
        roundtrip_exact(tmp, "int8_1sample", p_8_1)

        p_8_0 = os.path.join(tmp, "int8_0samp.wav")
        write_wav(p_8_0, b"", 44100, 2, 16)
        roundtrip_exact(tmp, "int16_0sample_empty", p_8_0)

        w8 = 2.0 * math.pi * 300.0 / 8000.0
        pcm8 = bytes(clamp_int(int(round(128.0 + 100.0 * math.sin(w8 * i))), 0, 255) for i in range(24000))
        p_8 = os.path.join(tmp, "int8_8khz.wav")
        write_wav(p_8, pcm8, 8000, 1, 8)
        roundtrip_exact(tmp, "int8_8kHz_mono", p_8)

        L, R = make_music_stereo(44100, 3.0)
        pcm16 = pack_i16_interleaved([[v * 32767.0 for v in L], [v * 32767.0 for v in R]])
        p_16 = os.path.join(tmp, "music16.wav")
        list_tail = b"LIST" + struct.pack("<I", 12) + b"INFOINAM\x04\x00\x00\x00Test"
        write_wav(p_16, pcm16, 44100, 2, 16, tail=list_tail)
        sizes_p = {}
        for p in range(5):
            tp = roundtrip_exact(tmp, f"int16_stereo_p{p}", p_16, [f"-p{p}"])
            if tp:
                sizes_p[p] = os.path.getsize(tp)
        print(f"    Preset curve (-p0..-p4): {sizes_p}")

        # 24-bit 6-channel surround (5.1)
        n6 = 48000 * 2
        w180 = 2.0 * math.pi * 180.0 / 48000.0
        w540 = 2.0 * math.pi * 540.0 / 48000.0
        w55 = 2.0 * math.pi * 55.0 / 48000.0
        base = [0.5 * math.sin(w180 * i) + 0.2 * math.sin(w540 * i) for i in range(n6)]
        rng6 = random.Random(7)
        raw24 = bytearray(n6 * 6 * 3)
        off = 0
        for i in range(n6):
            vals = (
                base[i] + 0.05 * rng6.gauss(0.0, 1.0),
                base[i - 2] * 0.92 + 0.05 * rng6.gauss(0.0, 1.0),
                0.8 * base[i] + 0.02 * rng6.gauss(0.0, 1.0),
                0.4 * math.sin(w55 * i),
                0.3 * base[i - 5] + 0.04 * rng6.gauss(0.0, 1.0),
                0.3 * base[i - 7] + 0.04 * rng6.gauss(0.0, 1.0),
            )
            for fv in vals:
                iv = clamp_int(int(round(fv * 8388607.0)), -8388608, 8388607)
                u = iv & 0xFFFFFF
                raw24[off] = u & 0xFF
                raw24[off + 1] = (u >> 8) & 0xFF
                raw24[off + 2] = (u >> 16) & 0xFF
                off += 3
        p_24_6 = os.path.join(tmp, "sur24_6ch.wav")
        write_wav(p_24_6, bytes(raw24), 48000, 6, 24, tail=list_tail, channel_mask=0x3F)
        roundtrip_exact(tmp, "int24_6ch_48kHz", p_24_6, ["-p2"])

        # 32-bit integer PCM with INT32_MIN / INT32_MAX extremes
        n32 = 44100
        i32_L = [int(round(L[i] * 2147483000.0)) for i in range(n32)]
        i32_R = [int(round(R[i] * 2147483000.0)) for i in range(n32)]
        i32_L[0], i32_L[1] = -2147483648, 2147483647
        i32_R[100], i32_R[101] = -2147483648, 2147483647
        p_32i = os.path.join(tmp, "int32_extremes.wav")
        write_wav(p_32i, pack_i32_interleaved([i32_L, i32_R]), 44100, 2, 32)
        roundtrip_exact(tmp, "int32_with_INT32_MIN_MAX", p_32i, ["-p2"])

        # 32-bit IEEE float PCM: (a) 24-bit integer origin & (b) NaN/Inf/-0.0/subnormal torture
        f32_24 = pack_f32_interleaved([
            [round(v * 8388607.0) / 8388608.0 for v in L],
            [round(v * 8388607.0) / 8388608.0 for v in R],
        ])
        p_f32_24 = os.path.join(tmp, "f32_from24.wav")
        write_wav(p_f32_24, f32_24, 44100, 2, 32, is_float=True)
        roundtrip_exact(tmp, "float32_24bit_origin", p_f32_24, ["-p2"])

        raw_f32 = bytearray(pack_f32_interleaved([[v * 1.8 for v in L], [v * 1.8 for v in R]]))
        specials = [
            0x00000000, 0x80000000, 0x00000001, 0x80000001,
            0x7F800000, 0xFF800000, 0x7FC00000, 0x7F800001,
            0xFFDEAD42, 0x4F000000,
        ]
        for idx, val in enumerate(specials):
            struct.pack_into("<I", raw_f32, (idx * 17) * 8, val)
            struct.pack_into("<I", raw_f32, (idx * 17 + 3) * 8 + 4, val ^ 0x80000000)
        p_f32_edge = os.path.join(tmp, "f32_ieee_torture.wav")
        write_wav(p_f32_edge, bytes(raw_f32), 44100, 2, 32, is_float=True, tail=list_tail)
        tp_f32 = roundtrip_exact(tmp, "float32_IEEE754_torture_NaN_Inf_neg0_subnorm", p_f32_edge, ["-p2"])

        # 64-bit IEEE double PCM: (a) 24-bit origin & (b) 52-bit payload NaN/Inf/-0.0 torture
        f64_24 = pack_f64_interleaved([
            [round(v * 8388607.0) / 8388608.0 for v in L[:44100]],
            [round(v * 8388607.0) / 8388608.0 for v in R[:44100]],
        ])
        p_f64_24 = os.path.join(tmp, "f64_from24.wav")
        write_wav(p_f64_24, f64_24, 44100, 2, 64, is_float=True)
        roundtrip_exact(tmp, "float64_24bit_origin", p_f64_24, ["-p2"])

        raw_f64 = bytearray(pack_f64_interleaved([
            [v * 1.654321098765432 for v in L[:44100]],
            [v * 1.654321098765432 for v in R[:44100]],
        ]))
        specials64 = [
            0x0000000000000000, 0x8000000000000000, 0x0000000000000001, 0x8000000000000001,
            0x7FF0000000000000, 0xFFF0000000000000, 0x7FF8000000000000, 0x7FF8DEAD12345678,
            0xFFF8CAFEBEEF0042, 0x41DFFFFFFFC00000,
        ]
        for idx, val in enumerate(specials64):
            struct.pack_into("<Q", raw_f64, (idx * 19) * 16, val)
            struct.pack_into("<Q", raw_f64, (idx * 19 + 5) * 16 + 8, val ^ 0x8000000000000000)
        p_f64_edge = os.path.join(tmp, "f64_ieee_torture.wav")
        write_wav(p_f64_edge, bytes(raw_f64), 44100, 2, 64, is_float=True, tail=list_tail)
        tp_f64 = roundtrip_exact(tmp, "float64_IEEE754_torture_52bitPayload", p_f64_edge, ["-p2"])

        # 16-channel correlated multitrack audio
        n16 = 24000
        stems = [[0.4 * math.sin(2.0 * math.pi * (110.0 * (k + 1)) * i / 48000.0) for i in range(n16)] for k in range(4)]
        rng16 = random.Random(16)
        chs16 = []
        for c in range(16):
            s0 = stems[c % 4]
            s1 = stems[(c + 1) % 4]
            sh = c % 5
            chs16.append([(0.7 * s0[i] + 0.25 * s1[i - sh] + 0.01 * rng16.gauss(0.0, 1.0)) * 32767.0 for i in range(n16)])
        p_16ch = os.path.join(tmp, "multi16ch.wav")
        write_wav(p_16ch, pack_i16_interleaved(chs16), 48000, 16, 16)
        roundtrip_exact(tmp, "int16_16channel_spanning_forest", p_16ch, ["-p2"])

        # 384 kHz ultra-high sample rate
        n384 = 96000
        w384 = 2.0 * math.pi * 1000.0 / 384000.0
        p_384 = os.path.join(tmp, "hi384k.wav")
        write_wav(p_384, pack_i16_interleaved([
            [28000.0 * math.sin(w384 * i) for i in range(n384)],
            [26000.0 * math.sin(w384 * i + 0.2) for i in range(n384)],
        ]), 384000, 2, 16)
        roundtrip_exact(tmp, "int16_384kHz_stereo", p_384, ["-p2"])

        p_rf64 = os.path.join(tmp, "test_rf64.wav")
        write_wav(p_rf64, pcm16[:44100 * 4], 44100, 2, 16, tail=list_tail, rf64=True)
        roundtrip_exact(tmp, "RF64_whole_file_archival", p_rf64, ["-p2"])

        p_sil = os.path.join(tmp, "silence.wav")
        write_wav(p_sil, bytes(44100 * 4), 44100, 2, 16)
        roundtrip_exact(tmp, "pure_silence", p_sil, ["-p2"])

        print("\n=== 2. Determinism (-tn1/-tn0/-tn4/-tn8) & -v & -fi ===")
        hashes = []
        for tn in (1, 0, 4, 8):
            out_t = os.path.join(tmp, f"det_tn{tn}.takx")
            r = run([TAKC, "-e", "-p2", f"-tn{tn}", "-overwrite", "-q", p_16, out_t])
            check(r.returncode == 0, f"encode -tn{tn}")
            hashes.append(sha256_file(out_t))
        check(len(set(hashes)) == 1, "byte-identical determinism across -tn1/-tn0/-tn4/-tn8")

        out_v = os.path.join(tmp, "ver.takx")
        rv = run([TAKC, "-e", "-p2", "-v", "-overwrite", "-q", p_16, out_v])
        check(rv.returncode == 0, "encode with -v built-in CRC-32 + MD5 verification")

        rfi = run([TAKC, "-fi", out_v])
        fi_txt = rfi.stdout.decode(errors="replace")
        check(rfi.returncode == 0 and "TAK-X" in fi_txt and "64-bit O(1)" in fi_txt,
              "-fi reports TAK-X metadata & 64-bit O(1) SeekTable")

        print("\n=== 3. O(1) 64-bit SeekTable Sample-Accurate --seek ===")
        sk1 = os.path.join(tmp, "seek1.wav")
        r_sk1 = run([TAKC, "-d", "--seek=51234:123456", "-overwrite", "-q", out_v, sk1])
        got_sk1 = read_wav_pcm(sk1)
        exp_sk1 = pcm16[51234 * 4:123456 * 4]
        check(r_sk1.returncode == 0 and got_sk1 == exp_sk1, "16-bit --seek=51234:123456 bit-exact PCM", f"{len(got_sk1)} B")

        sk2 = os.path.join(tmp, "seek2.wav")
        r_sk2 = run([TAKC, "-d", "--seek=1.0s:2.5s", "-overwrite", "-q", out_v, sk2])
        check(r_sk2.returncode == 0 and read_wav_pcm(sk2) == pcm16[44100 * 4:110250 * 4],
              "16-bit --seek=1.0s:2.5s bit-exact PCM")

        if tp_f32:
            sk_f = os.path.join(tmp, "seek_f32.wav")
            r_skf = run([TAKC, "-d", "--seek=0:1024", "-overwrite", "-q", tp_f32, sk_f])
            check(r_skf.returncode == 0 and read_wav_pcm(sk_f) == read_wav_pcm(p_f32_edge)[:1024 * 8],
                  "float32 IEEE-754 --seek=0:1024 bit-exact PCM (NaN/Inf/-0.0 preserved)")
        if tp_f64:
            sk_f64 = os.path.join(tmp, "seek_f64.wav")
            r_skf64 = run([TAKC, "-d", "--seek=0:1024", "-overwrite", "-q", tp_f64, sk_f64])
            check(r_skf64.returncode == 0 and read_wav_pcm(sk_f64) == read_wav_pcm(p_f64_edge)[:1024 * 16],
                  "float64 IEEE-754 --seek=0:1024 bit-exact PCM (52-bit NaN/Inf/-0.0 preserved)")

        dec_hashes = []
        for tn in (1, 0, 8):
            dt_out = os.path.join(tmp, f"pdec_tn{tn}.wav")
            r_pd = run([TAKC, "-d", f"-tn{tn}", "-md5", "-overwrite", "-q", out_v, dt_out])
            check(r_pd.returncode == 0, f"parallel decode -tn{tn}")
            dec_hashes.append(sha256_file(dt_out))
        check(len(set(dec_hashes)) == 1 and dec_hashes[0] == sha256_file(p_16),
              "parallel WorkerPool decode determinism (-tn1 == -tn0 == -tn8 == original WAV)")

        print("\n=== 4. Complexity-Constrained RD (-dcl / --max-decode-taps) & --strict-archival ===")
        rd_sizes = []
        for tag, extra in [("dcl0", ["-p4"]), ("dcl4", ["-p4", "-dcl=4.0"]), ("taps8", ["-p4", "--max-decode-taps=8"])]:
            tp = roundtrip_exact(tmp, f"rd_{tag}", p_16, extra)
            if tp:
                rd_sizes.append((tag, os.path.getsize(tp)))
        check(len(rd_sizes) == 3 and rd_sizes[0][1] <= rd_sizes[2][1],
              "complexity constraints actively steer size/tap Pareto tradeoff", str(rd_sizes))

        r_sa_ok = run([TAKC, "-e", "-x", "-p1", "--strict-archival", "-overwrite", "-q", p_16, os.path.join(tmp, "sa.takx")])
        check(r_sa_ok.returncode == 0, "--strict-archival succeeds on seekable WAV with -wm1")
        r_sa_wm0 = run([TAKC, "-e", "-x", "-wm0", "--strict-archival", "-overwrite", "-q", p_16, os.path.join(tmp, "sa0.takx")])
        check(r_sa_wm0.returncode != 0, "--strict-archival rejects -wm0")
        r_sa_pipe = run([TAKC, "-e", "-x", "--strict-archival", "-overwrite", "-q", "-", os.path.join(tmp, "sap.takx")],
                        stdin_bytes=open(p_16, "rb").read())
        check(r_sa_pipe.returncode != 0, "--strict-archival rejects stdin pipe")

        print("\n=== 5. Binary Stdin/Stdout Pipes ('-') & Magic-Byte Auto-Detection ===")
        raw_wav_bytes = open(p_16, "rb").read()
        rp1 = run([TAKC, "-e", "-x", "-p2", "-", "-"], stdin_bytes=raw_wav_bytes)
        check(rp1.returncode == 0 and rp1.stdout[:4] == b"TKX2", "stdin->stdout TAK-X encode pipe (TKX2)")
        rp2 = run([TAKC, "-d", "-", "-"], stdin_bytes=rp1.stdout)
        piped_wav = os.path.join(tmp, "piped_dec.wav")
        open(piped_wav, "wb").write(rp2.stdout)
        check(rp2.returncode == 0 and read_wav_pcm(piped_wav) == pcm16,
              "stdin->stdout auto-detected TAKX decode pipe bit-exact PCM")

        rp_tak = run([TAKC, "-e", "--compat", "-p2", "-", "-"], stdin_bytes=raw_wav_bytes)
        check(rp_tak.returncode == 0 and rp_tak.stdout[:4] == b"tBaK", "explicit --compat encodes TAK 2.3.3 (tBaK)")
        rp_tak_d = run([TAKC, "-d", "-", "-"], stdin_bytes=rp_tak.stdout)
        piped_tak_wav = os.path.join(tmp, "piped_tak_dec.wav")
        open(piped_tak_wav, "wb").write(rp_tak_d.stdout)
        check(rp_tak_d.returncode == 0 and read_wav_pcm(piped_tak_wav) == pcm16,
              "stdin->stdout auto-detected TAK 2.3.3 decode pipe bit-exact PCM")

        r_mutex = run([TAKC, "-e", "-tak", "-takx", "-overwrite", "-q", p_16, os.path.join(tmp, "mut.takx")])
        check(r_mutex.returncode != 0, "mutually exclusive -tak and -takx flags rejected cleanly")

        ref_takc = os.environ.get("TAKC_EXE", os.path.join(ROOT, "Reference", "Applications", "Takc.exe"))
        ref_cmd = ref_takc_cmd(ref_takc)
        compat_out = os.path.join(tmp, "compat_ref.tak")
        rc_c1 = run([TAKC, "-e", "--format=tak", "-p2", "-md5", "-overwrite", "-q", p_16, compat_out])
        if ref_cmd:
            ref_env = {**os.environ, "WINEDEBUG": "-all"}
            ref_arg = compat_out
            if ref_cmd[0] == "wine" and os.path.isabs(compat_out):
                wp = run(["winepath", "-w", compat_out], env=ref_env)
                ref_arg = wp.stdout.decode(errors="replace").strip() if wp.returncode == 0 else ("Z:" + compat_out.replace("/", "\\"))
            rc_c2 = run(ref_cmd + ["-t", "-silent", ref_arg], env=ref_env)
            check(rc_c1.returncode == 0 and rc_c2.returncode == 0,
                  "explicit --format=tak stream validated by official Reference Takc.exe")
        else:
            rc_c2 = run([TAKC, "-t", "-md5", "-silent", compat_out])
            check(rc_c1.returncode == 0 and rc_c2.returncode == 0,
                  "explicit --format=tak stream verified (reference Takc.exe not available)")

        stream_hdr = bytearray(open(p_16, "rb").read()[:44])
        struct.pack_into("<I", stream_hdr, 4, 0xFFFFFFFF)
        struct.pack_into("<I", stream_hdr, 40, 0xFFFFFFFF)
        rp3 = run([TAKC, "-e", "-x", "-p1", "-", os.path.join(tmp, "streamed.takx"), "-overwrite", "-q"],
                  stdin_bytes=bytes(stream_hdr) + pcm16)
        rp4 = run([TAKC, "-d", "-overwrite", "-q", os.path.join(tmp, "streamed.takx"), os.path.join(tmp, "streamed_dec.wav")])
        check(rp3.returncode == 0 and rp4.returncode == 0 and
              read_wav_pcm(os.path.join(tmp, "streamed_dec.wav")) == pcm16,
              "FFmpeg-style 0xFFFFFFFF streaming WAV pipe -> TAK-X -> valid WAV")

        print("\n=== 6. Native CRC-32 TagMeta (-tt) & Psychoacoustic Hybrid (.takx + .takxc) ===")
        tagged_p = os.path.join(tmp, "tagged.takx")
        rt1 = run([TAKC, "-e", "-x", "-p2", "-tt", "Artist=Test Artist", "-tt", "Title=Test Track",
                   "-overwrite", "-q", p_16, tagged_p])
        rt_fi = run([TAKC, "-fi", tagged_p])
        fi_out = rt_fi.stdout.decode(errors="replace")
        check(rt1.returncode == 0 and rt_fi.returncode == 0 and
              "Test Artist" in fi_out and "Test Track" in fi_out,
              "native CRC-32 TagMeta (-tt) stored and displayed by -fi")

        hyb_p = os.path.join(tmp, "hyb16.takx")
        hyb_c = hyb_p + "c"
        rh_enc = run([TAKC, "-e", "-x", "-p2", "-lossy3", "-c", "-overwrite", "-q", p_16, hyb_p])
        check(rh_enc.returncode == 0 and os.path.exists(hyb_p) and os.path.exists(hyb_c) and
              open(hyb_c, "rb").read(4) == b"TKXC",
              "hybrid -x -lossy3 -c creates .takx + TKXC .takxc sidecar",
              f"core={os.path.getsize(hyb_p)} B, corr={os.path.getsize(hyb_c)} B")

        hyb_lossy_wav = os.path.join(tmp, "hyb16_lossy.wav")
        rh_noc = run([TAKC, "-d", "-noc", "-overwrite", "-q", hyb_p, hyb_lossy_wav])
        orig_arr = array.array("h")
        orig_arr.frombytes(pcm16)
        lossy_arr = array.array("h")
        lossy_arr.frombytes(read_wav_pcm(hyb_lossy_wav))
        if sys.byteorder != "little":
            orig_arr.byteswap()
            lossy_arr.byteswap()
        sig_e = sum(float(x) * float(x) for x in orig_arr)
        err_e = sum(float(a - b) * float(a - b) for a, b in zip(orig_arr, lossy_arr))
        snr_db = 10.0 * math.log10(sig_e / max(1.0, err_e))
        check(rh_noc.returncode == 0 and snr_db > 25.0 and sha256_file(hyb_lossy_wav) != sha256_file(p_16),
              "standalone -noc decodes perceptual lossy core cleanly", f"SNR={snr_db:.1f} dB")

        hyb_exact_wav = os.path.join(tmp, "hyb16_exact.wav")
        rh_ex = run([TAKC, "-d", "-overwrite", "-q", hyb_p, hyb_exact_wav])
        check(rh_ex.returncode == 0 and sha256_file(hyb_exact_wav) == sha256_file(p_16),
              "hybrid .takx + .takxc restores 100% SHA-256 exact whole-file Int16 WAV")

        hyb_seek_wav = os.path.join(tmp, "hyb16_seek.wav")
        rh_sk = run([TAKC, "-d", "--seek=15000:60000", "-overwrite", "-q", hyb_p, hyb_seek_wav])
        check(rh_sk.returncode == 0 and read_wav_pcm(hyb_seek_wav) == pcm16[15000 * 4:60000 * 4],
              "hybrid .takx + .takxc O(1) --seek=15000:60000 bit-exact PCM")

        for htag, hsrc in [("Float32_IEEE", p_f32_edge), ("Float64_IEEE", p_f64_edge)]:
            hp = os.path.join(tmp, f"hyb_{htag}.takx")
            hd = os.path.join(tmp, f"hyb_{htag}_dec.wav")
            re_h = run([TAKC, "-e", "-x", "-p2", "-lossy2", "-c", "-overwrite", "-q", hsrc, hp])
            rd_h = run([TAKC, "-d", "-overwrite", "-q", hp, hd])
            check(re_h.returncode == 0 and rd_h.returncode == 0 and sha256_file(hd) == sha256_file(hsrc),
                  f"hybrid -lossy2 -c restores 100% SHA-256 exact {htag} WAV (incl. NaN/Inf/-0.0)")

        bad_c = bytearray(open(hyb_c, "rb").read())
        bad_c[len(bad_c) // 2] ^= 0xAA
        open(hyb_c, "wb").write(bad_c)
        rh_bad = run([TAKC, "-d", "-overwrite", "-q", hyb_p, os.path.join(tmp, "hyb_bad.wav")])
        check(rh_bad.returncode != 0, "rejects corrupted .takxc correction sidecar")

        print("\n=== 7. Hostile Corruption & Truncation Rejection ===")
        good = bytearray(open(out_v, "rb").read())
        corrupt_cases = [
            ("truncated_header", good[:16]),
            ("bad_magic", b"NOPE" + good[4:]),
            ("flipped_header_byte", good[:10] + bytes([good[10] ^ 1]) + good[11:]),
            ("flipped_frame_byte", good[:len(good) // 2] + bytes([good[len(good) // 2] ^ 0x55]) + good[len(good) // 2 + 1:]),
            ("truncated_mid_file", good[:len(good) // 2]),
            ("flipped_footer_crc", good[:-6] + bytes([good[-6] ^ 0xFF]) + good[-5:]),
        ]
        for cname, cbytes in corrupt_cases:
            cp = os.path.join(tmp, f"bad_{cname}.takx")
            open(cp, "wb").write(cbytes)
            rc = run([TAKC, "-t", "-q", cp])
            check(rc.returncode != 0, f"rejects corrupted stream ({cname})")

        print("\n=== 8. TAK-X v2.1 Features (FastRans16, Cascaded Huber-NLMS, Q15/Direct LPC, RangeClamp) ===")
        # Hard-clipped dynamic stereo signal to exercise RangeClamp, Q15/Direct LPC,
        # Mode 5 FastRans16, multi-stage Huber-NLMS (temporal + cross-channel), and wide stereo FIR.
        n_v21 = 20000
        a_clip = array.array("h", [0]) * (n_v21 * 2)
        for i in range(n_v21):
            t = 2.0 * math.pi * i / 44100.0
            env = 1.45 if ((i // 2500) % 2 == 0) else 0.35
            lv = env * (0.75 * math.sin(220.0 * t) + 0.45 * math.sin(554.37 * t + 0.3) + 0.2 * math.sin(1318.5 * t))
            rv = 0.85 * lv + 0.25 * env * math.cos(330.0 * t)
            a_clip[i * 2] = max(-32768, min(32767, int(round(lv * 32767.0))))
            a_clip[i * 2 + 1] = max(-32768, min(32767, int(round(rv * 32767.0))))
        if sys.byteorder != "little":
            a_clip.byteswap()
        p_clip = os.path.join(tmp, "v21_clipped.wav")
        write_wav(p_clip, a_clip.tobytes(), 44100, 2, 16)
        clip_sha = sha256_file(p_clip)

        v21_sizes = {}
        for vp in ("-p0", "-p1", "-p2", "-p3"):
            out_tx = os.path.join(tmp, f"v21_{vp[1:]}.takx")
            out_dw = os.path.join(tmp, f"v21_{vp[1:]}.wav")
            re_v = run([TAKC, "-e", "-x", vp, "-overwrite", "-q", p_clip, out_tx])
            rt_v = run([TAKC, "-t", "-md5", "-tn1", "-q", out_tx])
            rd_v = run([TAKC, "-d", "-md5", "-overwrite", "-q", out_tx, out_dw])
            check(re_v.returncode == 0 and rt_v.returncode == 0 and rd_v.returncode == 0 and
                  sha256_file(out_dw) == clip_sha,
                  f"TAK-X v2.1 {vp} clipped stereo roundtrip (1-thr -t + auto -d SHA-256 exact)",
                  f"{os.path.getsize(out_tx)} B")
            v21_sizes[vp] = os.path.getsize(out_tx)
        check(v21_sizes["-p2"] < v21_sizes["-p0"],
              "TAK-X v2.1 -p2 compresses tighter than -p0",
              f"p0={v21_sizes['-p0']} B -> p2={v21_sizes['-p2']} B")

        # Verify odd-length 24-bit stereo with -p3 (exercises 32-bit AVX2 Decorr FIR + wide Q15 LPC + Huber cascade)
        n_odd = 4111
        pcm24_odd = bytearray(n_odd * 6)
        for i in range(n_odd):
            t = 2.0 * math.pi * i / 48000.0
            l24 = max(-8388608, min(8388607, int(round((0.7 * math.sin(440.0 * t) + 0.25 * math.sin(1100.0 * t)) * 8388607.0))))
            r24 = max(-8388608, min(8388607, int(round((0.6 * math.sin(440.0 * t + 0.05) - 0.2 * math.cos(880.0 * t)) * 8388607.0))))
            pcm24_odd[i * 6 + 0:i * 6 + 3] = (l24 & 0xFFFFFF).to_bytes(3, "little")
            pcm24_odd[i * 6 + 3:i * 6 + 6] = (r24 & 0xFFFFFF).to_bytes(3, "little")
        p_24odd = os.path.join(tmp, "v21_24odd.wav")
        write_wav(p_24odd, bytes(pcm24_odd), 48000, 2, 24)
        out_24tx = os.path.join(tmp, "v21_24odd.takx")
        out_24dw = os.path.join(tmp, "v21_24odd_dec.wav")
        r24e = run([TAKC, "-e", "-x", "-p3", "-overwrite", "-q", p_24odd, out_24tx])
        r24d = run([TAKC, "-d", "-md5", "-overwrite", "-q", out_24tx, out_24dw])
        check(r24e.returncode == 0 and r24d.returncode == 0 and sha256_file(out_24dw) == sha256_file(p_24odd),
              "TAK-X v2.1 -p3 odd-length 24-bit/48kHz stereo SHA-256 exact",
              f"{os.path.getsize(out_24tx)} B")

        # Cross-check freshly encoded streams across all formats, hybrid, RF64, and --seek
        # with the independent Python reference decoder (PartB-Ref).
        ref_24 = ref_dec.decode_takx_bytes(open(out_24tx, "rb").read())
        check(hashlib.sha256(ref_24.wav_bytes).hexdigest() == sha256_file(p_24odd),
              "Independent reference decoder matches -p3 24-bit odd-length stereo bit-for-bit")
        ref_clip = ref_dec.decode_takx_bytes(open(os.path.join(tmp, "v21_p2.takx"), "rb").read())
        check(hashlib.sha256(ref_clip.wav_bytes).hexdigest() == clip_sha,
              "Independent reference decoder matches -p2 clipped stereo (RangeClamp + Huber) bit-for-bit")

        # Additional round-trip sweep formats verified directly through reference_decoder.py
        ref_cases = []
        p_ref_i8 = os.path.join(tmp, "ref_i8.wav")
        write_wav(p_ref_i8, bytes([(i * 13 + 128) & 0xFF for i in range(2048)]), 22050, 1, 8)
        ref_cases.append(("int8_mono_p0", p_ref_i8, ["-p0"]))

        p_ref_i32 = os.path.join(tmp, "ref_i32.wav")
        write_wav(p_ref_i32, pack_i32_interleaved([i32_L[:2048], i32_R[:2048]]), 44100, 2, 32)
        ref_cases.append(("int32_extremes_p2", p_ref_i32, ["-p2"]))

        p_ref_f32 = os.path.join(tmp, "ref_f32.wav")
        write_wav(p_ref_f32, bytes(raw_f32[:2048 * 8]), 44100, 2, 32, is_float=True, tail=list_tail)
        ref_cases.append(("float32_special_p2", p_ref_f32, ["-p2"]))

        p_ref_f64 = os.path.join(tmp, "ref_f64.wav")
        write_wav(p_ref_f64, bytes(raw_f64[:2048 * 16]), 44100, 2, 64, is_float=True, tail=list_tail)
        ref_cases.append(("float64_special_p2", p_ref_f64, ["-p2"]))

        p_ref_rf64 = os.path.join(tmp, "ref_rf64.wav")
        write_wav(p_ref_rf64, pcm16[:2048 * 4], 44100, 2, 16, tail=list_tail, rf64=True)
        ref_cases.append(("rf64_wavemeta_p2", p_ref_rf64, ["-p2"]))

        for rlabel, rwav, rflags in ref_cases:
            rtkx = os.path.join(tmp, f"ref_{rlabel}.takx")
            re_r = run([TAKC, "-e", "-x", *rflags, "-overwrite", "-q", rwav, rtkx])
            ref_r = ref_dec.decode_takx_bytes(open(rtkx, "rb").read()) if re_r.returncode == 0 else None
            check(re_r.returncode == 0 and ref_r is not None and
                  hashlib.sha256(ref_r.wav_bytes).hexdigest() == sha256_file(rwav),
                  f"Independent reference decoder matches freshly encoded {rlabel} bit-for-bit")

        # Fresh hybrid .takx + .takxc (lossless + standalone lossy + --seek) via reference_decoder.py
        p_ref_hyb_wav = os.path.join(tmp, "ref_hyb.wav")
        write_wav(p_ref_hyb_wav, pcm16[:2048 * 4], 44100, 2, 16, tail=list_tail)
        p_ref_hyb_tx = os.path.join(tmp, "ref_hyb.takx")
        p_ref_hyb_tc = p_ref_hyb_tx + "c"
        re_rh = run([TAKC, "-e", "-x", "-p2", "-lossy3", "-c", "-overwrite", "-q", p_ref_hyb_wav, p_ref_hyb_tx])
        rd_rh_noc = run([TAKC, "-d", "-noc", "-overwrite", "-q", p_ref_hyb_tx, os.path.join(tmp, "ref_hyb_noc.wav")])
        if re_rh.returncode == 0 and rd_rh_noc.returncode == 0:
            tx_b = open(p_ref_hyb_tx, "rb").read()
            tc_b = open(p_ref_hyb_tc, "rb").read()
            ref_h_ll = ref_dec.decode_takx_bytes(tx_b, tc_b)
            ref_h_lo = ref_dec.decode_takx_bytes(tx_b, None)
            ref_h_sk = ref_dec.decode_takx_bytes(tx_b, tc_b, (256, 1280))
            check(hashlib.sha256(ref_h_ll.wav_bytes).hexdigest() == sha256_file(p_ref_hyb_wav),
                  "Independent reference decoder matches freshly encoded hybrid lossless WAV bit-for-bit")
            check(hashlib.sha256(ref_h_lo.wav_bytes).hexdigest() == sha256_file(os.path.join(tmp, "ref_hyb_noc.wav")),
                  "Independent reference decoder matches freshly encoded hybrid -noc lossy WAV bit-for-bit")
            check(ref_h_sk.pcm_bytes == pcm16[256 * 4:1280 * 4],
                  "Independent reference decoder matches freshly encoded hybrid --seek=256:1280 bit-for-bit")
        else:
            check(False, "Fresh hybrid encode for reference decoder cross-check failed")

        # Multi-frame SeekTable jump --seek cross-check on out_v
        ref_mf_sk = ref_dec.decode_takx_bytes(open(out_v, "rb").read(), None, (51234, 53282))
        check(ref_mf_sk.pcm_bytes == pcm16[51234 * 4:53282 * 4],
              "Independent reference decoder matches multi-frame SeekTable --seek=51234:53282 bit-for-bit")

        print("\n=== 9. Damaged-File Recovery (--recover) ===")

        def parse_tkx2_audio_frames(blob: bytes):
            if blob[:4] != b"TKX2":
                raise ValueError("Not TKX2")
            pos = 34
            frames = []
            while pos < len(blob):
                ct = blob[pos]
                if ct == 0xFF:
                    break
                plen = int.from_bytes(blob[pos + 1:pos + 9], "little")
                if ct == 0x10:
                    f_start = int.from_bytes(blob[pos + 9:pos + 17], "little")
                    f_n = int.from_bytes(blob[pos + 17:pos + 21], "little")
                    frames.append((pos, plen, f_start, f_n))
                pos += 13 + plen
            return frames

        rec_inputs = [
            ("int16", out_v, pcm16, 4, 0x00),
        ]
        # Build multi-frame Int8, Int24, and Float32 files (70,000 samples @ 22.05 kHz >= 4 frames).
        n_rec = 70000
        pcm_rec_i8 = bytes(clamp_int(int(round(128.0 + 90.0 * math.sin(2.0 * math.pi * 330.0 * i / 22050.0))), 1, 254)
                           for i in range(n_rec))
        p_rec_i8_w = os.path.join(tmp, "rec_i8.wav")
        write_wav(p_rec_i8_w, pcm_rec_i8, 22050, 1, 8)
        p_rec_i8_tx = os.path.join(tmp, "rec_i8.takx")
        r_e8 = run([TAKC, "-e", "-x", "-p0", "-overwrite", "-q", p_rec_i8_w, p_rec_i8_tx])
        check(r_e8.returncode == 0, "encode multi-frame Int8 for --recover test")
        rec_inputs.append(("int8", p_rec_i8_tx, pcm_rec_i8, 1, 0x80))

        raw_rec_24 = bytearray(n_rec * 6)
        for i in range(n_rec):
            t24 = 2.0 * math.pi * 440.0 * i / 22050.0
            lv = int(round(0.6 * math.sin(t24) * 8388607.0))
            rv = int(round(0.55 * math.sin(t24 + 0.1) * 8388607.0))
            raw_rec_24[i * 6:i * 6 + 3] = (lv & 0xFFFFFF).to_bytes(3, "little")
            raw_rec_24[i * 6 + 3:i * 6 + 6] = (rv & 0xFFFFFF).to_bytes(3, "little")
        p_rec_i24_w = os.path.join(tmp, "rec_i24.wav")
        write_wav(p_rec_i24_w, bytes(raw_rec_24), 22050, 2, 24)
        p_rec_i24_tx = os.path.join(tmp, "rec_i24.takx")
        r_e24 = run([TAKC, "-e", "-x", "-p0", "-overwrite", "-q", p_rec_i24_w, p_rec_i24_tx])
        check(r_e24.returncode == 0, "encode multi-frame Int24 for --recover test")
        rec_inputs.append(("int24", p_rec_i24_tx, bytes(raw_rec_24), 6, 0x00))

        pcm_rec_f32 = pack_f32_interleaved([
            [round(0.5 * math.sin(2.0 * math.pi * 440.0 * i / 22050.0) * 8388607.0) / 8388608.0 for i in range(n_rec)]
        ])
        p_rec_f32_w = os.path.join(tmp, "rec_f32.wav")
        write_wav(p_rec_f32_w, pcm_rec_f32, 22050, 1, 32, is_float=True)
        p_rec_f32_tx = os.path.join(tmp, "rec_f32.takx")
        r_ef32 = run([TAKC, "-e", "-x", "-p0", "-overwrite", "-q", p_rec_f32_w, p_rec_f32_tx])
        check(r_ef32.returncode == 0, "encode multi-frame Float32 for --recover test")
        rec_inputs.append(("float32", p_rec_f32_tx, pcm_rec_f32, 4, 0x00))

        for label, tkx_path, orig_pcm, frame_bytes, silence_byte in rec_inputs:
            raw_tkx = bytearray(open(tkx_path, "rb").read())
            frames = parse_tkx2_audio_frames(bytes(raw_tkx))
            check(len(frames) >= 4, f"--recover fixture {label} has >=4 frames ({len(frames)})")
            if len(frames) < 4:
                continue

            # Flip byte inside Frame 1 body
            pos1, plen1, f1_s, f1_n = frames[1]
            mut1 = bytearray(raw_tkx)
            mut1[pos1 + 24] ^= 0x3C
            dmg1_tx = os.path.join(tmp, f"dmg_{label}_f1.takx")
            open(dmg1_tx, "wb").write(mut1)

            norm_out = os.path.join(tmp, f"norm_{label}_fail.wav")
            rn_fail = run([TAKC, "-d", "-overwrite", "-q", dmg1_tx, norm_out])
            check(rn_fail.returncode == 1 and not os.path.exists(norm_out),
                  f"normal decode rejects byte-flipped {label} and leaves no output")

            rec1_wav = os.path.join(tmp, f"rec_{label}_f1.wav")
            rr1 = run([TAKC, "-d", "--recover", "-overwrite", dmg1_tx, rec1_wav])
            rr1_err = rr1.stderr.decode(errors="replace")
            got_pcm1 = read_wav_pcm(rec1_wav) if os.path.exists(rec1_wav) else b""
            b0 = f1_s * frame_bytes
            b1 = (f1_s + f1_n) * frame_bytes
            ok1 = (
                rr1.returncode == 2
                and "damaged frame(s) replaced with silence" in rr1_err
                and f"{f1_n} samples" in rr1_err
                and len(got_pcm1) == len(orig_pcm)
                and got_pcm1[:b0] == orig_pcm[:b0]
                and got_pcm1[b0:b1] == bytes([silence_byte]) * (b1 - b0)
                and got_pcm1[b1:] == orig_pcm[b1:]
            )
            check(ok1, f"--recover {label} frame-1 body flip -> exit 2, exact silence, undamaged frames bit-exact")

        # Additional Int16 recovery checks: CRC flip, PayloadLength flip (SeekTable resync), multi-frame flip, clean=0, invalid flags=1
        raw_16 = open(out_v, "rb").read()
        frames_16 = parse_tkx2_audio_frames(raw_16)
        if len(frames_16) >= 4:
            # 1) CRC-32 flip in Frame 2
            pos2, plen2, f2_s, f2_n = frames_16[2]
            mut_crc = bytearray(raw_16)
            mut_crc[pos2 + 9 + plen2] ^= 0x01
            p_crc = os.path.join(tmp, "dmg_int16_crc.takx")
            open(p_crc, "wb").write(mut_crc)
            w_crc = os.path.join(tmp, "rec_int16_crc.wav")
            r_crc = run([TAKC, "-d", "--recover", "-overwrite", p_crc, w_crc])
            pcm_crc = read_wav_pcm(w_crc) if os.path.exists(w_crc) else b""
            c0, c1 = f2_s * 4, (f2_s + f2_n) * 4
            check(r_crc.returncode == 2 and pcm_crc[:c0] == pcm16[:c0] and
                  pcm_crc[c0:c1] == b"\x00" * (c1 - c0) and pcm_crc[c1:] == pcm16[c1:],
                  "--recover Int16 frame-2 CRC byte flip -> exit 2, undamaged frames bit-exact")

            # 2) PayloadLength byte flip in Frame 1 (forces SeekTable resync)
            p1, pl1, f1s, f1n = frames_16[1]
            mut_len = bytearray(raw_16)
            mut_len[p1 + 2] ^= 0xFF
            p_len = os.path.join(tmp, "dmg_int16_plen.takx")
            open(p_len, "wb").write(mut_len)
            w_len = os.path.join(tmp, "rec_int16_plen.wav")
            r_len = run([TAKC, "-d", "--recover", "-overwrite", p_len, w_len])
            pcm_len = read_wav_pcm(w_len) if os.path.exists(w_len) else b""
            l0, l1 = f1s * 4, (f1s + f1n) * 4
            check(r_len.returncode == 2 and pcm_len[:l0] == pcm16[:l0] and
                  pcm_len[l0:l1] == b"\x00" * (l1 - l0) and pcm_len[l1:] == pcm16[l1:],
                  "--recover Int16 frame-1 PayloadLength flip -> SeekTable resync, undamaged frames bit-exact")

            # 3) Multi-frame flips (Frame 0 + Frame 2)
            p0, _pl0, f0s, f0n = frames_16[0]
            mut_2 = bytearray(raw_16)
            mut_2[p0 + 25] ^= 0x80
            mut_2[pos2 + 25] ^= 0x40
            p_2 = os.path.join(tmp, "dmg_int16_multi.takx")
            open(p_2, "wb").write(mut_2)
            w_2 = os.path.join(tmp, "rec_int16_multi.wav")
            r_2 = run([TAKC, "-d", "--recover", "-overwrite", p_2, w_2])
            pcm_2 = read_wav_pcm(w_2) if os.path.exists(w_2) else b""
            a0, a1 = f0s * 4, (f0s + f0n) * 4
            check(r_2.returncode == 2
                  and f"2/{len(frames_16)} damaged frame(s)" in r_2.stderr.decode(errors="replace")
                  and pcm_2[a0:a1] == b"\x00" * (a1 - a0)
                  and pcm_2[a1:c0] == pcm16[a1:c0]
                  and pcm_2[c0:c1] == b"\x00" * (c1 - c0)
                  and pcm_2[c1:] == pcm16[c1:],
                  "--recover Int16 two damaged frames -> exit 2, intermediate/trailing frames bit-exact")

        # 4) Undamaged file with --recover exits 0 and matches PCM bit-for-bit
        w_clean = os.path.join(tmp, "rec_int16_clean.wav")
        r_clean = run([TAKC, "-d", "--recover", "-overwrite", out_v, w_clean])
        check(r_clean.returncode == 0 and read_wav_pcm(w_clean) == pcm16,
              "--recover on undamaged file exits 0 and decodes bit-exactly")

        # 5) Invalid combinations / fatal corrupt header -> exit 1
        r_bad_seek = run([TAKC, "-d", "--recover", "--seek=0:100", out_v, w_clean])
        check(r_bad_seek.returncode == 1, "--recover combined with --seek exits 1")
        bad_hdr_p = os.path.join(tmp, "bad_header_rec.takx")
        open(bad_hdr_p, "wb").write(b"NOPE" + raw_16[4:])
        r_bad_hdr = run([TAKC, "-d", "--recover", "-overwrite", bad_hdr_p, w_clean])
        check(r_bad_hdr.returncode == 1, "--recover on corrupt stream header exits 1")

    print(f"\nTAK-X VERIFICATION SUMMARY: PASS={passed}, FAIL={failed}")
    print(f"SUMMARY [test_takx]: PASS={passed}, FAIL={failed}, TOTAL={passed + failed}")
    sys.exit(0 if failed == 0 else 1)


if __name__ == "__main__":
    main()
