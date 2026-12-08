#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Conformance test suite for TAK-X (TKX2 / v2.1) and TKXC hybrid vectors.

Verifies every valid and invalid stream in `tests/conformance/manifest.json`
against the built `takc` binary without modifying the repository tree:
  - SHA-256 integrity of all vector and sidecar files
  - Bitstream feature-presence checks against each valid vector's `features` tags
  - Full `-t` verify, bit-exact `-d` decode, `-noc` standalone lossy decode
    (asserting non-zero hybrid correction `lossy != lossless`), and `--seek`
  - Complete R8.1-R8.96 invalid-vector coverage asserting exact exit code == 1
    (never a crash/signal) AND matching `expected_error` substring in stderr
"""

from __future__ import annotations

import hashlib
import json
import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Set

ROOT = Path(__file__).resolve().parent.parent
CONF_DIR = ROOT / "tests" / "conformance"
MANIFEST_PATH = CONF_DIR / "manifest.json"


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def resolve_takc() -> Path:
    env_bin = os.environ.get("TAKC_BIN")
    candidates: list[Path] = []
    if env_bin:
        candidates.append(Path(env_bin))
    for rel in (
        "build/bin/takc.exe",
        "build/bin/Release/takc.exe",
        "build/bin/takc",
        "takc.exe",
        "takc",
    ):
        candidates.append(ROOT / rel)
    for p in candidates:
        if p.is_file():
            return p.resolve()
    raise FileNotFoundError("Could not locate built takc binary (set TAKC_BIN).")


def detect_stream_features(takx_bytes: bytes, has_corr: bool) -> Set[str]:
    """Lightweight parser scanning a valid TKX2 bitstream to confirm declared features exist."""
    feats: Set[str] = set()
    fmt = takx_bytes[6]
    ch = struct.unpack_from("<H", takx_bytes, 12)[0]
    fmt_names = {0: "int8", 1: "int16", 2: "int24", 3: "int32", 4: "float32", 5: "float64"}
    if fmt in fmt_names:
        feats.add(fmt_names[fmt])
    if ch == 1:
        feats.add("mono")
    elif ch == 2:
        feats.add("stereo")
    elif ch == 6:
        feats.add("multich_6ch")
    if has_corr:
        feats.add(f"hybrid_{fmt_names.get(fmt, str(fmt))}")

    def scan_int_frame(body: bytes, channels: int, n_samples: int) -> None:
        pos = 0
        hdr0 = body[pos]
        decorr = body[pos + 1]
        pos += 2
        if (hdr0 & 0x1F) > 0:
            feats.add("common_wb")
        fdiff = (hdr0 >> 5) & 3
        if fdiff == 2:
            feats.add("frame_diff_2")
        feats.add(f"decorr_{decorr}")

        def skip_edge(p: int) -> int:
            nt = body[p + 3]
            return p + 4 + nt * 2

        if decorr in (4, 5, 6, 7):
            ne = body[pos]
            pos += 1
            for _ in range(ne):
                pos = skip_edge(pos)
        pf = body[pos]
        pos += 1
        if pf == 1:
            feats.add("post_fir")
            pos = skip_edge(pos)

        for _ in range(channels):
            ch_hdr = body[pos]
            pos += 1
            if ch_hdr & 1:
                feats.add("all_zero_ch")
                continue
            if ((ch_hdr >> 1) & 0x1F) > 0:
                feats.add("extra_wb")
            multi = bool(ch_hdr & 0x80)
            nh = body[pos]
            pos += 1
            if (nh & 0x80) == 0:
                nm = nh & 3
                if nm in (1, 2, 3):
                    feats.add(f"legacy_nlms_{nm}")
            else:
                nst = nh & 7
                has_clamp = bool(nh & 8)
                if nst > 0:
                    feats.add("huber_nlms")
                for _ in range(nst):
                    b0 = body[pos]
                    pos += 3
                    tc = b0 & 7
                    bc = (b0 >> 6) & 1
                    leak = bool(b0 & 0x80)
                    if leak:
                        feats.add("huber_leak")
                    if tc != 0 and bc == 0:
                        feats.add("huber_b4")
                    if tc == 6:
                        feats.add("huber_cross_32")
                    elif tc == 7:
                        feats.add("huber_cross_64")
                if has_clamp:
                    ct = body[pos]
                    pos += 1
                    feats.add("range_clamp")
                    feats.add(f"range_clamp_{ct}")
                    if ct == 1:
                        pos += 4
                    elif ct == 2:
                        pos += 8

            nsf = 1
            if multi:
                nsf = body[pos]
                pos += 1 + (nsf - 1) * 2
            for _ in range(nsf):
                sff = body[pos]
                pos += 1
                gm = sff & 3
                has_dsh = bool(sff & 4)
                has_ltp = bool(sff & 8)
                has_sp = bool(sff & 0x10)
                is_dir = bool(sff & 0x40)
                if not is_dir and gm == 3:
                    feats.add("parcor_grid_3")
                if has_dsh:
                    feats.add("dshift")
                    pos += 1
                p_ord = body[pos]
                pos += 1
                if p_ord > 0:
                    b0 = body[pos]
                    pos += 1
                    if b0 & 0x80:
                        nb = (b0 & 0x7F) | (body[pos] << 7)
                        pos += 1
                    else:
                        nb = b0
                    pos += nb
                if has_ltp:
                    pos += 8
                if has_sp:
                    feats.add("sparse_lpc")
                    ks = body[pos]
                    pos += 1 + ks * 4

            rlen = struct.unpack_from("<I", body, pos)[0]
            pos += 4
            rpay = body[pos : pos + rlen]
            pos += rlen
            rmode = rpay[0]
            feats.add(f"res_mode_{rmode}")
            if rmode == 4:
                rfl = rpay[1]
                rsh = rfl & 3
                rmm = (rfl >> 4) & 3
                feats.add(f"mode4_mod_{rmm}")
                # Check initial 7-bit scale in trajectory for row (3, 15)
                moff = 3 if rmm == 2 else 2
                init_sc = rpay[moff + 2] & 0x7F
                if rsh == 3 and init_sc == 15:
                    feats.add("mode4_row_3_15")
            elif rmode == 5:
                rsh = rpay[1] & 7
                feats.add(f"mode5_shape_{rsh}")

    pos = 34
    n_frames = 0
    total_samples = 0
    while pos < len(takx_bytes):
        ct = takx_bytes[pos]
        if ct == 0xFF:
            total_samples = struct.unpack_from("<Q", takx_bytes, pos + 1)[0]
            break
        plen = struct.unpack_from("<Q", takx_bytes, pos + 1)[0]
        pl = takx_bytes[pos + 9 : pos + 9 + plen]
        pos += 9 + plen + 4
        if ct == 0x03:
            feats.add("tag_meta")
        elif ct == 0x02:
            cnt = struct.unpack_from("<I", pl, 0)[0]
            if cnt == 0:
                feats.add("empty_seek_table")
        elif ct == 0x10:
            n_frames += 1
            f_n = struct.unpack_from("<I", pl, 8)[0]
            body = pl[12:]
            if fmt in (0, 1, 2, 3):
                scan_int_frame(body, ch, f_n)
            elif fmt == 4:
                fmode = body[0]
                if fmode == 0x00:
                    feats.add("float32_mode_00")
                else:
                    ilen = struct.unpack_from("<I", body, 2)[0]
                    scan_int_frame(body[6 : 6 + ilen], ch, f_n)
                    cpos = 6 + ilen
                    for _ in range(ch):
                        mtz = body[cpos]
                        cpos += 1
                        if mtz == 24:
                            feats.add("float32_mant_tz_24")
                        else:
                            tl = struct.unpack_from("<I", body, cpos)[0]
                            cpos += 4 + tl
                            hl = struct.unpack_from("<I", body, cpos)[0]
                            cpos += 4 + hl
            elif fmt == 5:
                fmode = body[0]
                if fmode == 0x00:
                    feats.add("float64_mode_00")
                else:
                    ilen = struct.unpack_from("<I", body, 2)[0]
                    scan_int_frame(body[6 : 6 + ilen], ch, f_n)
                    cpos = 6 + ilen
                    for _ in range(ch):
                        mtz = body[cpos]
                        cpos += 1
                        if mtz == 53:
                            feats.add("float64_mant_tz_53")
                        else:
                            tl = struct.unpack_from("<I", body, cpos)[0]
                            cpos += 4 + tl
                            hl = struct.unpack_from("<I", body, cpos)[0]
                            cpos += 4 + hl
    if n_frames > 1:
        feats.add("multiframe")
    if total_samples == 0:
        feats.add("zero_samples")
    return feats


def main() -> int:
    takc = resolve_takc()
    manifest = json.loads(MANIFEST_PATH.read_text(encoding="utf-8"))

    passed = 0
    failed = 0

    def check(label: str, cond: bool, detail: str = "") -> None:
        nonlocal passed, failed
        if cond:
            passed += 1
            print(f"  [PASS] {label}")
        else:
            failed += 1
            print(f"  [FAIL] {label}" + (f": {detail}" if detail else ""))

    with tempfile.TemporaryDirectory(prefix="takx_conformance_") as td:
        tmp = Path(td)

        for entry in manifest["valid"]:
            name = str(entry["name"])
            takx_path = CONF_DIR / str(entry["takx"])
            check(f"{name}: vector sha256", takx_path.is_file() and sha256_file(takx_path) == entry["takx_sha256"])

            # Verify declared bitstream features actually exist (App2-E4)
            declared = set(entry.get("features", []))
            detected = detect_stream_features(takx_path.read_bytes(), bool(entry.get("hybrid")))
            # Meta-features verified by decoded WAV content/seek/hybrid checks rather than bitstream header alone
            content_features = {"float_special_bits", "float64_snan", "nonzero_correction", "seek_cross_frame"}
            missing_feats = sorted((declared - content_features) - detected)
            check(f"{name}: features present", not missing_feats, f"missing {missing_feats}")

            # Verify mode (-t)
            p_ver = subprocess.run([str(takc), "-t", str(takx_path)], capture_output=True, text=True)
            check(f"{name}: verify (-t)", p_ver.returncode == 0, p_ver.stderr.strip())

            # Full lossless decode (-d)
            dec_wav = tmp / f"{name}.wav"
            p_dec = subprocess.run([str(takc), "-d", "-overwrite", str(takx_path), str(dec_wav)], capture_output=True, text=True)
            ok_dec = p_dec.returncode == 0 and dec_wav.is_file() and sha256_file(dec_wav) == entry["expected_wav_sha256"]
            check(f"{name}: bit-exact decode", ok_dec, p_dec.stderr.strip())

            if "float64_snan" in declared and dec_wav.is_file():
                snan_bytes = struct.pack("<Q", 0x7FF0000000000001)
                check(f"{name}: Float64 sNaN preserved", snan_bytes in dec_wav.read_bytes())

            if entry.get("hybrid"):
                corr_path = CONF_DIR / str(entry["takxc"])
                check(f"{name}: sidecar sha256", corr_path.is_file() and sha256_file(corr_path) == entry["takxc_sha256"])
                check(
                    f"{name}: non-zero hybrid correction",
                    entry["expected_lossy_wav_sha256"] != entry["expected_wav_sha256"],
                    "lossy SHA-256 equals lossless SHA-256",
                )

                lossy_wav = tmp / f"{name}_lossy.wav"
                p_noc = subprocess.run(
                    [str(takc), "-d", "-noc", "-overwrite", str(takx_path), str(lossy_wav)],
                    capture_output=True,
                    text=True,
                )
                ok_noc = (
                    p_noc.returncode == 0
                    and lossy_wav.is_file()
                    and sha256_file(lossy_wav) == entry["expected_lossy_wav_sha256"]
                )
                check(f"{name}: standalone lossy (-noc)", ok_noc, p_noc.stderr.strip())

            if "seek_range" in entry:
                seek_wav = tmp / f"{name}_seek.wav"
                p_seek = subprocess.run(
                    [str(takc), "-d", f"--seek={entry['seek_range']}", "-overwrite", str(takx_path), str(seek_wav)],
                    capture_output=True,
                    text=True,
                )
                ok_seek = (
                    p_seek.returncode == 0
                    and seek_wav.is_file()
                    and sha256_bytes(seek_wav.read_bytes()[44:]) == entry["expected_seek_pcm_sha256"]
                )
                check(f"{name}: seek ({entry['seek_range']})", ok_seek, p_seek.stderr.strip())

        # Verify complete R8.1-R8.96 coverage
        seen_rules = {str(e.get("spec_rule", "")) for e in manifest["invalid"]}
        expected_rules = {f"R8.{i}" for i in range(1, 97)}
        missing_rules = sorted(expected_rules - seen_rules)
        check("invalid: complete R8.1-R8.96 rule coverage", not missing_rules, f"missing {missing_rules}")

        for entry in manifest["invalid"]:
            name = str(entry["name"])
            inv_path = CONF_DIR / str(entry["takx"])
            exp_err = str(entry["expected_error"])
            corr_rel = entry.get("takxc")
            seek_spec = entry.get("seek")

            check(
                f"invalid/{name}: specific expected_error needle",
                len(exp_err) >= 15 and exp_err.strip() != "TAK-X",
                f"too short/generic expected_error='{exp_err}'",
            )
            check(f"invalid/{name}: vector sha256", inv_path.is_file() and sha256_file(inv_path) == entry["takx_sha256"])
            if corr_rel:
                cpath = CONF_DIR / str(corr_rel)
                check(f"invalid/{name}: sidecar sha256", cpath.is_file() and sha256_file(cpath) == entry["takxc_sha256"])

            if not seek_spec:
                t_cmd = [str(takc), "-t"]
                if corr_rel:
                    t_cmd.append(f"-c={CONF_DIR / str(corr_rel)}")
                t_cmd.append(str(inv_path))
                p_ver = subprocess.run(t_cmd, capture_output=True, text=True)
                ok_t = p_ver.returncode == 1 and (exp_err.lower() in p_ver.stderr.lower())
                check(
                    f"invalid/{name}: rejected by -t ({entry.get('spec_rule')})",
                    ok_t,
                    f"rc={p_ver.returncode}, exp='{exp_err}', stderr='{p_ver.stderr.strip()}'",
                )

            out_wav = tmp / f"inv_{name}.wav"
            d_cmd = [str(takc), "-d", "-overwrite"]
            if seek_spec:
                d_cmd.append(f"--seek={seek_spec}")
            if corr_rel:
                d_cmd.append(f"-c={CONF_DIR / str(corr_rel)}")
            d_cmd += [str(inv_path), str(out_wav)]
            p_dec = subprocess.run(d_cmd, capture_output=True, text=True)
            ok_d = p_dec.returncode == 1 and (exp_err.lower() in p_dec.stderr.lower())
            check(
                f"invalid/{name}: rejected by -d ({entry.get('spec_rule')})",
                ok_d,
                f"rc={p_dec.returncode}, exp='{exp_err}', stderr='{p_dec.stderr.strip()}'",
            )

        # Verify pinned v2.1.1 (31a6b3b) backwards-compatibility conformance vectors (FAIL if missing!).
        v211_dir = CONF_DIR / "v2_1_1"
        v211_manifest_path = v211_dir / "manifest.json"
        check("v2.1.1: pinned manifest present", v211_manifest_path.is_file(), f"missing {v211_manifest_path}")
        if v211_manifest_path.is_file():
            v211 = json.loads(v211_manifest_path.read_text(encoding="utf-8"))
            for entry in v211.get("valid", []):
                name = str(entry["name"])
                tpath = v211_dir / str(entry["takx"])
                check(f"v2.1.1/{name}: vector sha256", tpath.is_file() and sha256_file(tpath) == entry["takx_sha256"])
                out_w = tmp / f"v211_{name}.wav"
                d_args = [str(takc), "-d", "-overwrite"]
                if entry.get("hybrid"):
                    cpath = v211_dir / str(entry["takxc"])
                    check(
                        f"v2.1.1/{name}: sidecar sha256",
                        cpath.is_file() and sha256_file(cpath) == entry["takxc_sha256"],
                    )
                    d_args.append(f"-c={cpath}")
                d_args += [str(tpath), str(out_w)]
                p_d = subprocess.run(d_args, capture_output=True, text=True)
                ok_w = p_d.returncode == 0 and out_w.is_file() and sha256_file(out_w) == entry["expected_wav_sha256"]
                check(f"v2.1.1/{name}: decode matches original 2.1.1 WAV sha256", ok_w, p_d.stderr.strip())

                if entry.get("hybrid") and "expected_lossy_wav_sha256" in entry:
                    out_l = tmp / f"v211_{name}_lossy.wav"
                    p_l = subprocess.run(
                        [str(takc), "-d", "-noc", "-overwrite", str(tpath), str(out_l)],
                        capture_output=True,
                        text=True,
                    )
                    ok_l = (
                        p_l.returncode == 0
                        and out_l.is_file()
                        and sha256_file(out_l) == entry["expected_lossy_wav_sha256"]
                    )
                    check(f"v2.1.1/{name}: standalone lossy (-noc) matches 2.1.1 sha256", ok_l, p_l.stderr.strip())

                if "seek_range" in entry and "expected_seek_pcm_sha256" in entry:
                    out_s = tmp / f"v211_{name}_seek.wav"
                    s_args = [str(takc), "-d", f"--seek={entry['seek_range']}", "-overwrite"]
                    if entry.get("hybrid"):
                        s_args.append(f"-c={v211_dir / str(entry['takxc'])}")
                    s_args += [str(tpath), str(out_s)]
                    p_s = subprocess.run(s_args, capture_output=True, text=True)
                    ok_s = (
                        p_s.returncode == 0
                        and out_s.is_file()
                        and sha256_bytes(out_s.read_bytes()[44:]) == entry["expected_seek_pcm_sha256"]
                    )
                    check(f"v2.1.1/{name}: seek ({entry['seek_range']}) matches 2.1.1 sha256", ok_s, p_s.stderr.strip())
            for entry in v211.get("invalid", []):
                name = str(entry["name"])
                ipath = v211_dir / str(entry["takx"])
                check(f"v2.1.1/invalid/{name}: vector sha256", ipath.is_file() and sha256_file(ipath) == entry["takx_sha256"])
                out_w = tmp / f"v211_inv_{name}.wav"
                p_d = subprocess.run(
                    [str(takc), "-d", "-overwrite", str(ipath), str(out_w)],
                    capture_output=True,
                    text=True,
                )
                check(
                    f"v2.1.1/invalid/{name}: rejected with exit 1",
                    p_d.returncode == 1,
                    f"rc={p_d.returncode}, stderr='{p_d.stderr.strip()}'",
                )

    total = passed + failed
    print(f"SUMMARY [test_conformance]: PASS={passed}, FAIL={failed}, TOTAL={total}")
    return 0 if failed == 0 and total > 0 else 1


if __name__ == "__main__":
    sys.exit(main())
