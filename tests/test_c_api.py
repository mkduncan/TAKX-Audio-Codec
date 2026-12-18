#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Verifies the TAK-X C11 API against the CLI across every committed test stream."""

from __future__ import annotations

import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
GUID_PCM = b"\x01\x00\x00\x00\x00\x00\x10\x00\x80\x00\x00\xaa\x00\x38\x9b\x71"
GUID_FLT = b"\x03\x00\x00\x00\x00\x00\x10\x00\x80\x00\x00\xaa\x00\x38\x9b\x71"


def parse_wav(path: Path) -> tuple[int, int, int, int, bytes, bytes, bytes]:
    raw = path.read_bytes()
    if len(raw) < 44 or raw[8:12] != b"WAVE" or raw[:4] not in (b"RIFF", b"RF64"):
        raise ValueError(f"Unsupported WAV: {path}")
    off = 12
    fmt_tag = ch = bps = 0
    sr = mask = 0
    ds64_data = None
    data_start = data_size = None
    while off + 8 <= len(raw):
        cid = raw[off : off + 4]
        csz = struct.unpack_from("<I", raw, off + 4)[0]
        body = off + 8
        if cid == b"ds64" and csz >= 24:
            _, ds64_data, _ = struct.unpack_from("<QQQ", raw, body)
        elif cid == b"fmt " and csz >= 16:
            fmt_tag, ch, sr, _, _, bps = struct.unpack_from("<HHIIHH", raw, body)
            if fmt_tag == 0xFFFE and csz >= 40:
                mask = struct.unpack_from("<I", raw, body + 20)[0]
                guid = raw[body + 24 : body + 40]
                if guid == GUID_PCM:
                    fmt_tag = 1
                elif guid == GUID_FLT:
                    fmt_tag = 3
        elif cid == b"data":
            data_start = body
            data_size = ds64_data if (raw[:4] == b"RF64" and csz == 0xFFFFFFFF and ds64_data is not None) else csz
            break
        off = body + csz + (csz & 1)
    if data_start is None or data_size is None:
        raise ValueError(f"No data chunk in {path}")
    if fmt_tag == 1:
        c_fmt = {8: 0, 16: 1, 24: 2, 32: 3}[bps]
    elif fmt_tag == 3:
        c_fmt = {32: 4, 64: 5}[bps]
    else:
        raise ValueError(f"Unsupported fmt_tag {fmt_tag} in {path}")
    head = raw[:data_start]
    pcm = raw[data_start : data_start + data_size]
    tail = raw[data_start + data_size :]
    return c_fmt, ch, sr, mask, head, pcm, tail


def run_ok(cmd: list[str]) -> None:
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if p.returncode != 0:
        raise RuntimeError(f"Command failed ({p.returncode}): {cmd}\nSTDOUT:\n{p.stdout}\nSTDERR:\n{p.stderr}")


def main() -> int:
    takc = os.environ.get("TAKC_BIN")
    c_test = os.environ.get("TAKX_C_TEST_BIN")
    ex_bin = os.environ.get("TAKX_TO_WAV_BIN")
    if not takc or not c_test:
        print("Set TAKC_BIN and TAKX_C_TEST_BIN", file=sys.stderr)
        return 2

    run_ok([c_test, "--self-test"])

    takx_streams = sorted(
        list((ROOT / "tests" / "conformance" / "vectors").glob("*.takx"))
        + list((ROOT / "tests" / "conformance" / "v2_1_1" / "vectors").glob("*.takx"))
    )
    assert takx_streams, "No committed .takx conformance vectors found"

    wav_streams = sorted((ROOT / "tests" / "fixtures" / "wavs").glob("*.wav"))
    assert wav_streams, "No committed .wav fixtures found"

    with tempfile.TemporaryDirectory(prefix="takx_c_api_") as td:
        tmp = Path(td)

        # 1. Decode every committed .takx stream (seekable + unseekable + seek-check + takx_to_wav)
        #    and assert decoded PCM equals `takc -d -noc` byte-for-byte.
        for idx, vec in enumerate(takx_streams):
            cli_wav = tmp / f"cli_{idx}.wav"
            c_pcm = tmp / f"c_{idx}.pcm"
            c_pcm_ns = tmp / f"c_ns_{idx}.pcm"
            run_ok([takc, "-d", "-noc", "-overwrite", str(vec), str(cli_wav)])
            _, _, _, _, _, ref_pcm, _ = parse_wav(cli_wav)
            ref_pcm_path = tmp / f"ref_{idx}.pcm"
            ref_pcm_path.write_bytes(ref_pcm)

            run_ok([c_test, "--decode", str(vec), str(c_pcm), "--chunk", "509"])
            if c_pcm.read_bytes() != ref_pcm:
                raise AssertionError(f"Decoded PCM mismatch (seekable) on {vec.name}")

            run_ok([c_test, "--decode", str(vec), str(c_pcm_ns), "--chunk", "211", "--noseek"])
            if c_pcm_ns.read_bytes() != ref_pcm:
                raise AssertionError(f"Decoded PCM mismatch (unseekable) on {vec.name}")

            run_ok([c_test, "--seek-check", str(vec), str(ref_pcm_path)])

            if ex_bin and idx < 4:
                ex_wav = tmp / f"ex_{idx}.wav"
                run_ok([ex_bin, str(vec), str(ex_wav)])
                _, _, _, _, _, ex_pcm, _ = parse_wav(ex_wav)
                if ex_pcm != ref_pcm:
                    raise AssertionError(f"takx_to_wav PCM mismatch on {vec.name}")

        # 2. Reject every committed invalid .takx fixture that `takc -t -noc` rejects (non-zero return, no crash).
        invalid_streams = sorted(
            list((ROOT / "tests" / "conformance" / "invalid").glob("*.takx"))
            + list((ROOT / "tests" / "conformance" / "v2_1_1" / "invalid").glob("*.takx"))
        )
        rejected_invalid = 0
        for vec in invalid_streams:
            cli_p = subprocess.run([takc, "-t", "-noc", str(vec)], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            if cli_p.returncode == 0:
                continue
            p = subprocess.run([c_test, "--decode", str(vec), "-"], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            if p.returncode == 0:
                raise AssertionError(f"C decoder unexpectedly accepted invalid fixture {vec.name}")
            if p.returncode < 0:
                raise AssertionError(f"C decoder crashed (signal {-p.returncode}) on {vec.name}")
            rejected_invalid += 1

        # 3. Encode every committed WAV fixture across every preset (-p0..-p4m) plus -p2e/-p2m on
        #    loud_st/my_s16_44_st (guarding max_compression -> extra_search), -wm1 with head/tail,
        #    and --unknown-len, asserting encoded bytes equal `takc` CLI.
        checked_enc = 0
        for idx, wav in enumerate(wav_streams):
            c_fmt, ch, sr, mask, head, pcm, tail = parse_wav(wav)
            pcm_p = tmp / f"w_{idx}.pcm"
            head_p = tmp / f"w_{idx}.head"
            tail_p = tmp / f"w_{idx}.tail"
            pcm_p.write_bytes(pcm)
            head_p.write_bytes(head)
            tail_p.write_bytes(tail)

            # (cli_flag, preset_num, max_comp, extra_flag, threads)
            presets: list[tuple[str, str, str, bool, str]] = [
                ("p0", "0", "0", False, "1"),
                ("p1", "1", "0", False, "1"),
                ("p2", "2", "0", False, "1"),
                ("p3", "3", "0", False, "0"),
                ("p4", "4", "0", False, "0"),
                ("p4m", "4", "1", False, "0"),
            ]
            if wav.name in ("loud_st.wav", "my_s16_44_st.wav"):
                presets.append(("p2e", "2", "0", True, "0"))
                presets.append(("p2m", "2", "1", False, "0"))
            for pflag, pnum, pmax, extra, th in presets:
                cli_wm0 = tmp / f"cli_w_{idx}_{pflag}_wm0.takx"
                c_wm0 = tmp / f"c_w_{idx}_{pflag}_wm0.takx"
                run_ok([takc, "-e", "-x", f"-{pflag}", "-wm0", f"-tn{th}", "-overwrite", str(wav), str(cli_wm0)])
                cmd = [c_test, "--encode", str(pcm_p), str(c_wm0), str(c_fmt), str(ch), str(sr), str(mask), pnum, pmax, th]
                if extra:
                    cmd.append("--extra")
                run_ok(cmd)
                if c_wm0.read_bytes() != cli_wm0.read_bytes():
                    raise AssertionError(f"Encoded bytes mismatch (-wm0 -{pflag}) on {wav.name}")
                checked_enc += 1

            # Also verify -wm1 (with wave_head/wave_tail) and --unknown-len with 2 threads on -p0.
            cli_wm1 = tmp / f"cli_w_{idx}_p0_wm1.takx"
            c_wm1 = tmp / f"c_w_{idx}_p0_wm1.takx"
            run_ok([takc, "-e", "-x", "-p0", "-wm1", "-tn2", "-overwrite", str(wav), str(cli_wm1)])
            cmd = [c_test, "--encode", str(pcm_p), str(c_wm1), str(c_fmt), str(ch), str(sr), str(mask), "0", "0", "2", "--head", str(head_p)]
            if tail:
                cmd += ["--tail", str(tail_p)]
            if idx % 2 == 1:
                cmd.append("--unknown-len")
            run_ok(cmd)
            if c_wm1.read_bytes() != cli_wm1.read_bytes():
                raise AssertionError(f"Encoded bytes mismatch (-wm1 -p0) on {wav.name}")
            checked_enc += 1

        # 4. Re-encode every decoded conformance vector with C API vs `takc -e -x -p0 -wm0`, plus
        #    -p3 and -p4m parity on compact non-Int16/float conformance vectors when present.
        checked_hi_vec_fmts: set[int] = set()
        for idx, vec in enumerate(takx_streams):
            cli_wav = tmp / f"cli_{idx}.wav"
            c_fmt, ch, sr, mask, _, pcm, _ = parse_wav(cli_wav)
            pcm_p = tmp / f"ref_{idx}.pcm"
            cli_out = tmp / f"cli_v_{idx}.takx"
            c_out = tmp / f"c_v_{idx}.takx"
            run_ok([takc, "-e", "-x", "-p0", "-wm0", "-tn1", "-overwrite", str(cli_wav), str(cli_out)])
            run_ok([c_test, "--encode", str(pcm_p), str(c_out), str(c_fmt), str(ch), str(sr), str(mask), "0", "0", "1"])
            if c_out.read_bytes() != cli_out.read_bytes():
                raise AssertionError(f"Encoded bytes mismatch (-wm0 -p0) on decoded {vec.name}")
            checked_enc += 1
            if c_fmt in (0, 3, 4, 5) and c_fmt not in checked_hi_vec_fmts and len(pcm) <= 65536 and len(pcm) > 0:
                checked_hi_vec_fmts.add(c_fmt)
                for pflag, pnum, pmax in [("p3", "3", "0"), ("p4", "4", "0"), ("p4m", "4", "1")]:
                    cli_h = tmp / f"cli_vh_{idx}_{pflag}.takx"
                    c_h = tmp / f"c_vh_{idx}_{pflag}.takx"
                    run_ok([takc, "-e", "-x", f"-{pflag}", "-wm0", "-tn0", "-overwrite", str(cli_wav), str(cli_h)])
                    run_ok([c_test, "--encode", str(pcm_p), str(c_h), str(c_fmt), str(ch), str(sr), str(mask), pnum, pmax, "0"])
                    if c_h.read_bytes() != cli_h.read_bytes():
                        raise AssertionError(f"Encoded bytes mismatch (-wm0 -{pflag}) on decoded {vec.name}")
                    checked_enc += 1

    total_checks = 1 + len(takx_streams) * 3 + min(len(takx_streams), 4 if ex_bin else 0) + rejected_invalid + checked_enc
    print(
        f"C API CLI-parity PASS: decoded+seek-checked {len(takx_streams)} conformance vectors, "
        f"rejected {rejected_invalid} invalid vectors, encoded {checked_enc} stream/preset pairs byte-identical to CLI."
    )
    print(f"SUMMARY [c_api_cli_parity]: PASS={total_checks}, FAIL=0, TOTAL={total_checks}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
