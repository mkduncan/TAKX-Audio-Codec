#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""takc shows the progress of a single TAK-X file on a terminal, and only there."""

import argparse
import os
import re
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_folder_convert as fc

ROOT = Path(__file__).resolve().parent.parent
PROGRESS = re.compile(r"(\d+\.\d) %(?:, (\d+:\d\d) left)?")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--takc", default=os.environ.get("TAKC_BIN", ""))
    ns = ap.parse_args()
    takc = ns.takc or str(ROOT / "build" / "bin" / ("takc.exe" if os.name == "nt" else "takc"))
    on_terminal = fc.run_with_pty if os.name == "posix" else fc.run_with_conpty
    failed = 0

    def check(cond: bool, label: str, detail: str = "") -> None:
        nonlocal failed
        failed += not cond
        print(f"  [{'PASS' if cond else 'FAIL'}] {label}" + (f" ({detail})" if detail else ""))

    def shown(text: str) -> tuple[list[float], list[str]]:
        found = PROGRESS.findall(text)
        return [float(p) for p, _ in found], [left for _, left in found if left]

    with tempfile.TemporaryDirectory(prefix="takx_progress_") as tmp_str:
        tmp = Path(tmp_str)
        wav, takx = tmp / "in.wav", tmp / "out.takx"
        fc.write_wav_16s(wav, fc.make_pcm16_stereo(88200, 7) * 30)  # one minute
        short = tmp / "short.wav"
        fc.write_wav_16s(short, fc.make_pcm16_stereo(88200, 7) * 10)

        encode = [takc, "-e", "-x", "-p2", "-tn1", "-overwrite", str(wav), str(takx)]
        rc, text, _ = on_terminal(encode, tag_token="left", timeout_s=100.0)
        percents, times = shown(text)
        check(rc == 0 and takx.is_file(), "encoding on a terminal succeeds", f"rc={rc}")
        check(
            len(percents) >= 3 and percents == sorted(percents) and percents[-1] <= 100.0 and len(times) >= 1,
            "encoding on a terminal shows a rising percentage and the time left",
            f"percent={percents[:3]}..{percents[-1:]}, left={times[:3]}",
        )
        check("TAK-X encoded:" in text, "the summary follows")

        rc, text, _ = on_terminal([takc, "-e", "-q", *encode[2:]], tag_token="left", timeout_s=100.0)
        check(rc == 0 and not shown(text)[0], "-q shows no progress on a terminal")

        encode_tak = [takc, "-e", "-tak", "-p2", "-tn1", "-md5", "-overwrite", str(short), str(tmp / "out.tak")]
        rc, text, _ = on_terminal(encode_tak, tag_token="left", timeout_s=100.0)
        percents, _ = shown(text)
        check(rc == 0 and len(percents) >= 2 and percents == sorted(percents), "encoding a .tak file shows progress", f"rc={rc}, percent={percents[:3]}")
        check("MD5: " in text, "the MD5 of the .tak file follows")

        for label, cmd in (
            ("encoding a .tak file", encode_tak),
            ("encoding", [takc, "-e", "-x", "-p0", "-v", "-overwrite", str(wav), str(tmp / "p0.takx")]),
            ("testing", [takc, "-t", str(takx)]),
            ("decoding", [takc, "-d", "-overwrite", str(takx), str(tmp / "out.wav")]),
        ):
            r = fc.run_takc(cmd[0], cmd[1:])
            check(r.returncode == 0 and "\r" not in r.stdout and not shown(r.stdout)[1], f"{label} into a pipe shows no progress", r.stdout[:80] if "\r" in r.stdout else "")

        # A damaged file: the error starts on a clean line.
        data = bytearray(takx.read_bytes())
        data[len(data) // 2] ^= 0xFF
        bad = tmp / "bad.takx"
        bad.write_bytes(data)
        r = fc.run_takc(takc, ["-t", str(bad)])
        check(r.returncode != 0 and r.stderr.startswith("Error"), "a damaged file is reported", r.stderr.strip()[:120])

    print(f"\nSummary: {failed} failed")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
