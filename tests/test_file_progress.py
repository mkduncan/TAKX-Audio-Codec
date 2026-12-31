#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""takc shows the progress of a single TAK-X file and of a folder on a terminal, and only there.

`--estimate` also measures the time left that a folder run shows (POSIX only; the machine should do nothing else).
"""

import argparse
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_folder_convert as fc

ROOT = Path(__file__).resolve().parent.parent
PROGRESS = re.compile(r"(\d+\.\d) %(?:, (\d+:\d\d) left)?")
FOLDER = re.compile(r"\[(?:encode|decode|verify) (\d+)/(\d+) +(\d+)% (\d+)s(?:, (\d+):(\d\d) left)?")


def estimates(cmd: list[str]) -> tuple[int, float, list[tuple[float, int]]]:
    """The exit code, the duration, and each time left in seconds with the moment at which it was shown."""
    import pty

    master, slave = pty.openpty()
    start = time.monotonic()
    proc = subprocess.Popen(cmd, stdout=slave, stderr=subprocess.PIPE, close_fds=True)
    os.close(slave)
    shown = []
    while True:
        try:
            chunk = os.read(master, 4096)
        except OSError:
            break  # the other end is closed
        if not chunk:
            break
        for match in FOLDER.finditer(chunk.decode("utf-8", errors="replace")):
            if match[5]:
                shown.append((time.monotonic() - start, int(match[5]) * 60 + int(match[6])))
    os.close(master)
    proc.stderr.read()
    return proc.wait(), time.monotonic() - start, shown


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--takc", default=os.environ.get("TAKC_BIN", ""))
    ap.add_argument("--estimate", action="store_true")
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

    with tempfile.TemporaryDirectory(prefix="takx_folder_progress_") as tmp_str:
        tmp = Path(tmp_str)
        music, library = tmp / "music", tmp / "library"
        music.mkdir()
        piece = fc.make_pcm16_stereo(88200, 7)
        for name, pieces in (("a", 1), ("b", 1), ("c", 1), ("d", 24)):
            fc.write_wav_16s(music / f"{name}.wav", piece * pieces)
        encode = [takc, "-e", "-x", "-p2", "-tn1", str(music), str(library)]

        def folder(text: str) -> tuple[list[int], list[int]]:
            found = FOLDER.findall(text)
            return [int(f[2]) for f in found], [int(f[4]) * 60 + int(f[5]) for f in found if f[4]]

        rc, text, _ = on_terminal(encode, tag_token="left", timeout_s=100.0)
        percents, left = folder(text)
        in_last = sorted({p for p in percents if 12 < p < 100})  # the other three are a ninth of all
        check(rc == 0 and percents == sorted(percents) and len(in_last) >= 3, "the percentage rises inside a long file", f"rc={rc}, {percents}")
        check(len(left) >= 1, "a folder run shows the time left", f"{left}")
        os.utime(music / "a.wav", (1, 1))
        os.utime(music / "d.wav", (1, 1))
        rc, text, _ = on_terminal(encode, tag_token="left", timeout_s=100.0)
        percents, _ = folder(text)
        check(rc == 0 and percents == sorted(percents) and len([p for p in percents if 5 < p < 90]) >= 3, "files that are skipped do not count", f"rc={rc}, {percents}")
        rc, text, _ = on_terminal([takc, "--verify", str(library)], tag_token="left", timeout_s=100.0)
        check(rc == 0 and folder(text)[0] == sorted(folder(text)[0]), "--verify", f"rc={rc}, {folder(text)[0]}")
        for label, cmd in (("encoding", [takc, "-e", "-x", "-p0", "-overwrite", str(music), str(library)]), ("verifying", [takc, "--verify", str(library)]), ("decoding", [takc, "-d", "-f=flac", str(library), str(tmp / "flac")])):
            r = fc.run_takc(cmd[0], cmd[1:])
            check(r.returncode == 0 and "\r" not in r.stdout and not folder(r.stdout)[0], f"{label} a folder into a pipe shows no progress", r.stdout[:80])

        if ns.estimate:
            mixed = tmp / "mixed"
            mixed.mkdir()
            for i, pieces in enumerate((3, 40, 1, 12, 25, 2, 1, 60, 5, 30)):  # each piece lasts two seconds
                fc.write_wav_16s(mixed / f"{i}.wav", piece * pieces)
            for label, cmd in (
                ("-p4m", [takc, "-e", "-x", "-p4m", str(mixed), str(tmp / "p4m")]),
                ("-p2, one thread", [takc, "-e", "-x", "-p2", "-tn1", str(mixed), str(tmp / "p2")]),
            ):
                rc, total, shown = estimates(cmd)
                at = next(((t, seconds) for t, seconds in shown if t >= total / 4), None)
                error = abs(at[1] - (total - at[0])) / (total - at[0]) if at else 1.0
                check(
                    rc == 0 and error <= 0.2,
                    f"{label}: after a quarter of the time, the time left is right within 20%",
                    f"{total:.1f} s; at {at[0]:.1f} s it says {at[1]} s, and it was {total - at[0]:.1f} s: {error:.1%}" if at else f"rc={rc}, {total:.1f} s, {shown}",
                )

    print(f"\nSummary: {failed} failed")
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
