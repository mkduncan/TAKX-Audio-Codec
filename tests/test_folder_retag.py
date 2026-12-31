#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""End-to-end tests of folder conversion when only the tags of a source are new: the audio of its output is kept and not
encoded again, the output is byte for byte that of a new conversion, and in any doubt the source is converted.

Works with an unpacked packaged takc: pass `--takc <path>` or set `TAKC_BIN`. Needs only the Python standard library.
`--speed` measures instead how much faster 200 files are retagged than converted at -p4m, and fails below 10 times.
"""
from __future__ import annotations

import argparse
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from test_flac_cuesheet import build_cuesheet_block, extract_flac_blocks, write_flac_with_blocks
from test_folder_convert import build_picture_block, make_minimal_png, make_pcm16_stereo, resolve_takc, write_wav_16s
from test_folder_record import reports
from test_folder_source import (
    FOLDERS,
    RECORD,
    find_flac_audio_offset,
    find_tak_audio_offset,
    find_takx_audio_offset,
    flip_byte_in_file,
)

FRAMES = 1500
STOPPED = 99  # exit code of a program that TAKC_TEST_STOP ended
FIND_AUDIO = {".flac": find_flac_audio_offset, ".tak": find_tak_audio_offset, ".takx": find_takx_audio_offset}
LYRICS = "\n".join(f"Line {i}: für Élise, ночь, 夜" for i in range(20))


def picture(kind: int, seed: int, extra: int = 0) -> bytes:
    png = make_minimal_png(2, 2, seed) + bytes(extra)
    return build_picture_block(kind, "image/png", "", 2, 2, 24, 0, png)


def tags_of(i: int, new: bool) -> tuple[list[tuple[str, str]], list[bytes], list[bytes]]:
    """Tags, cue sheets and pictures of the i-th file, before and after somebody edits them."""
    kind = i % 5
    if not new:
        if kind == 3:
            return [], [], []
        return [("TITLE", f"Song {i:03d}"), ("ARTIST", "One"), ("ARTIST", "Two")], [], [picture(3, i)]
    if kind == 1:  # all tags removed
        return [], [], []
    if kind == 2:  # the file keeps its size
        return [("TITLE", f"Soñg{i:03d}"), ("ARTIST", "One"), ("ARTIST", "Two")], [], [picture(3, i)]
    if kind == 4:
        return [("ALBUM", "Ein Ton")], [build_cuesheet_block(FRAMES)], [picture(3, i + 1000)]
    return (
        [("TITLE", f"New {i} é"), *(("ARTIST", a) for a in ("Eins", "Две", "三")), ("LYRICS", LYRICS)],
        [],
        [picture(3, i + 2000), picture(4, i + 3000)],
    )


def audio_of(path: Path) -> bytes:
    """What a file holds between its tags: the frames of the audio as they are stored."""
    data = path.read_bytes()
    if path.suffix == ".flac":
        pos = 4
        while True:
            last = data[pos] & 0x80
            pos += 4 + int.from_bytes(data[pos + 1 : pos + 4], "big")
            if last:
                return data[8:42] + data[pos:]
    if path.suffix == ".tak":
        end = data.find(b"APETAGEX")
        return data if end < 0 else data[:end]
    frames, pos = b"", 32
    while pos + 13 <= len(data) and data[pos] != 0xFF:
        end = pos + 13 + struct.unpack_from("<Q", data, pos + 1)[0]
        if data[pos] == 0x01:
            frames += data[pos:end]
        pos = end
    return frames


def files_in(root: Path) -> dict[str, bytes]:
    return {str(p.relative_to(root)): p.read_bytes() for p in root.rglob("*") if p.is_file() and p.name != RECORD}


def parse_counts(stdout: str) -> tuple[int, int, int, int, int]:
    """total, converted, retagged, skipped, failed"""
    m = re.search(r"^Files: (\d+) total \((\d+) (?:converted|to convert), (?:(\d+) (?:retagged|to retag), )?(\d+) (?:skipped|to skip), (\d+) (?:failed|to fail)\)$", stdout, re.M)
    assert m, f"no summary in {stdout!r}"
    return tuple(int(g or 0) for g in m.groups())  # type: ignore[return-value]


def measure_speed(takc: str) -> int:
    """200 files of 6 seconds, which are one of 20 pieces of noise and tones each."""
    rng = random.Random(4)
    with tempfile.TemporaryDirectory(prefix="takx_retag_speed_") as td:
        work = Path(td)
        wavs, pieces, src, lib = (work / n for n in ("wav", "flac", "music", "library"))
        for d in (wavs, src):
            d.mkdir()
        for i in range(20):
            samples = bytearray()
            a = b = 0.0
            for n in range(6 * 44100):
                a = 0.995 * a + rng.gauss(0.0, 160.0)
                b = 0.9 * b + rng.gauss(0.0, 60.0)
                samples += struct.pack("<hh", *(max(-32768, min(32767, int(v))) for v in (a + b, a - b)))
            write_wav_16s(wavs / f"{i}.wav", bytes(samples))

        def run(*args: object) -> tuple[float, str]:
            t0 = time.perf_counter()
            r = subprocess.run([takc, *map(str, args)], stdin=subprocess.DEVNULL, capture_output=True, text=True, encoding="utf-8", errors="replace")
            assert r.returncode == 0, r.stderr
            return time.perf_counter() - t0, r.stdout

        run("-e", "-x", "-p0", "-q", wavs, work / "takx")
        run("-d", "-f=flac", "-q", work / "takx", pieces)

        def write_sources(new: bool) -> None:
            for i in range(200):
                data = (pieces / f"{i % 20}.flac").read_bytes()
                text = f"TITLE=Song {i} {'edited' if new else ''}".encode()
                comment = struct.pack("<I4sII", 4, b"test", 1, len(text)) + text
                block = b"\x84" + len(comment).to_bytes(3, "big") + comment
                (src / f"{i}.flac").write_bytes(data[:4] + b"\x00" + data[5:42] + block + data[42:])

        write_sources(False)
        convert_time, out = run("-e", "-x", "-p4m", "-q", src, lib)
        assert parse_counts(out) == (200, 200, 0, 0, 0), out
        write_sources(True)
        retag_time, out = run("-e", "-x", "-p4m", "-q", src, lib)
        assert parse_counts(out) == (200, 0, 200, 0, 0), out
        ratio = convert_time / retag_time
        print(f"200 files of 6 seconds at -p4m: converted in {convert_time:.2f} s, retagged in {retag_time:.2f} s, {ratio:.1f} times as fast")
        run("-e", "-x", "-p4m", "-q", src, work / "fresh")
        if files_in(lib) != files_in(work / "fresh"):
            print("[FAIL] the outputs differ from those of a new conversion")
            return 1
        if ratio < 10.0:
            print("[FAIL] less than 10 times as fast")
            return 1
    return 0


def main() -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    parser = argparse.ArgumentParser()
    parser.add_argument("--takc", default=None)
    parser.add_argument("--speed", action="store_true")
    args = parser.parse_args()
    takc = os.path.abspath(resolve_takc(args.takc))
    if not os.path.exists(takc):
        print(f"[FAIL] takc binary not found: {takc}")
        return 1
    if args.speed:
        return measure_speed(takc)

    counts = {"passed": 0, "failed": 0}

    def check(cond: bool, label: str, detail: str = "") -> None:
        counts["passed" if cond else "failed"] += 1
        print(f"  [{'PASS' if cond else 'FAIL'}] {label}" + (f" ({detail})" if detail and not cond else ""))

    def run(*cli_args: object, stop: str = "", **how: object) -> subprocess.CompletedProcess[str]:
        env = {**os.environ, **({"TAKC_TEST_STOP": stop} if stop else {})}
        if "preexec_fn" in how:
            env["LLVM_PROFILE_FILE"] = os.devnull  # with a limit for the size of files, the profile would be cut off
        return subprocess.run(
            [takc, *map(str, cli_args)],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            env=env,
            **how,
        )

    def convert(*cli_args: object) -> None:
        r = run(*cli_args, "-q")
        assert r.returncode == 0, r.stderr

    def output_of(r: subprocess.CompletedProcess[str]) -> str:
        return f"rc={r.returncode}, out={r.stdout[-700:]!r}, err={r.stderr[-400:]!r}"

    with tempfile.TemporaryDirectory(prefix="takx_retag_") as td:
        work = Path(td)
        dates = iter(range(1, 1_000_000))

        def replace(path: Path, data: bytes) -> None:
            """Writes a file with a date of its own, whatever the clock of the file system resolves."""
            path.write_bytes(data)
            st = path.stat()
            os.utime(path, ns=(st.st_atime_ns, st.st_mtime_ns + next(dates) * 1_000_000_000))

        # =====================================================================
        print("=== 1. 200 files with new tags ===")
        # =====================================================================
        encode_takx = ("-e", "-x", "-p1")
        encode_tak = ("-e", "-tak", "-p1", "-md5", "-tt", "ALBUMARTIST=Alle")
        decode_flac = ("-d", "-f=flac")
        first = 0
        for name, options, copy_ext, formats in (
            ("to .takx", encode_takx, ".takx", {".flac": 80, ".tak": 20}),
            ("to .tak", encode_tak, ".tak", {".flac": 20, ".takx": 20}),
            ("to .flac", decode_flac, ".flac", {".takx": 40, ".tak": 20}),
        ):
            print(f"--- {name} ---")
            base = work / name.replace(" ", "_")
            src, lib, fresh = base / "Müsic", base / "Library", base / "fresh"
            before, after = base / "before", base / "after"
            for ext, count in formats.items():
                for i in range(first, first + count):
                    rel = f"{FOLDERS[i % len(FOLDERS)]}/Track {i:03d} $a & b.flac"
                    samples = make_pcm16_stereo(FRAMES, 5000 + i)
                    for root, new in ((before, False), (after, True)):
                        path = root / ext / rel
                        path.parent.mkdir(parents=True, exist_ok=True)
                        write_flac_with_blocks(path, samples, *tags_of(i, new))
                first += count
                for root in (before, after):
                    if ext == ".flac":
                        shutil.copytree(root / ext, root / "all", dirs_exist_ok=True)
                    else:
                        convert("-e", "-tak" if ext == ".tak" else "-x", "-p0", "-md5", root / ext, root / f"{ext}-made")
                        (root / f"{ext}-made" / RECORD).unlink()
                        shutil.copytree(root / f"{ext}-made", root / "all", dirs_exist_ok=True)
            shutil.copytree(before / "all", src)
            total = sum(formats.values())
            r = run(*options, "-q", src, lib)
            check(parse_counts(r.stdout) == (total, total, 0, 0, 0) and r.returncode == 0, f"{total} files are converted", output_of(r))
            old = {rel: audio_of(lib / rel) for rel in files_in(lib)}
            for rel, data in files_in(after / "all").items():
                replace(src / rel, data)

            state = {**files_in(base), "record": (lib / RECORD).read_bytes()}
            r = run(*options, "--dry-run", src, lib)
            check(
                parse_counts(r.stdout) == (total, 0, total, 0, 0)
                and r.returncode == 0
                and len(re.findall(r"^Would retag: .* -> ", r.stdout, re.M)) == total
                and {**files_in(base), "record": (lib / RECORD).read_bytes()} == state,
                "--dry-run names all of them as retagged and writes nothing",
                output_of(r),
            )
            r = run(*options, "-q", src, lib)
            check(
                parse_counts(r.stdout) == (total, 0, total, 0, 0) and r.returncode == 0 and not r.stderr,
                f"{total} files are retagged, and none is encoded",
                output_of(r),
            )
            convert(*options, src, fresh)
            retagged, converted = files_in(lib), files_in(fresh)
            check(
                {rel: audio_of(lib / rel) for rel in retagged} == old,
                "the frames of the audio are those of before",
            )
            check(
                retagged == converted and len(retagged) == total,
                "every file is byte for byte that of a new conversion",
                f"{len(retagged)} files, different: {sorted(rel for rel in retagged if retagged[rel] != converted.get(rel))[:4]}",
            )
            if copy_ext == ".flac":
                full = next(p for p in sorted(lib.rglob("*.flac")) if len(extract_flac_blocks(p)[2]) == 2)
                tags, _, pictures = extract_flac_blocks(full)
                check(
                    [v for k, v in tags if k == "ARTIST"] == ["Eins", "Две", "三"] and ("LYRICS", LYRICS) in tags and len(set(pictures)) == 2,
                    "3 artists, 2 pictures and a text of 20 lines have arrived",
                    str(tags)[:300],
                )
            r = run(*options, "-q", src, lib)
            check(parse_counts(r.stdout) == (total, 0, 0, total, 0) and "retagged" not in r.stdout, "the next run skips all of them", output_of(r))
            r = run("--verify", "--source", src, lib)
            check(
                r.returncode == 0 and not reports(r.stdout, "Changed") and not reports(r.stdout, "Damaged") and f"{total} ok" in r.stdout.lower().replace("unchanged", "ok"),
                "--verify --source finds all originals as recorded",
                output_of(r),
            )

        # =====================================================================
        print("=== 2. What is retagged and what is converted ===")
        # =====================================================================
        src, lib = work / "one", work / "one library"

        def compare_with_fresh(label: str, expected: tuple[int, int, int, int, int], *options: object, same_messages: bool = True) -> None:
            """The next run has these counts, and its outputs are those of a new conversion."""
            dry = run(*options, "--dry-run", src, lib)
            r = run(*options, "-q", src, lib)
            fresh = work / "one fresh"
            shutil.rmtree(fresh, ignore_errors=True)
            new = run(*options, "-q", src, fresh)
            check(
                parse_counts(r.stdout) == expected
                and parse_counts(dry.stdout) == expected
                and r.returncode == new.returncode == 0
                and files_in(lib) == files_in(fresh)
                and (not same_messages or r.stderr == new.stderr),
                label,
                f"{output_of(r)}; dry run {output_of(dry)}; new {new.stderr[-300:]!r}",
            )

        def start_with(files: dict[str, bytes], *options: object) -> None:
            for root in (src, lib):
                shutil.rmtree(root, ignore_errors=True)
            src.mkdir()
            for file, data in files.items():
                (src / file).write_bytes(data)
            convert(*options, src, lib)

        pcm = make_pcm16_stereo(FRAMES, 77)
        scratch = work / "scratch.flac"

        def flac(title: str, samples: bytes = pcm, pictures: list[bytes] | None = None, *, md5: bool = True) -> bytes:
            write_flac_with_blocks(scratch, samples, [("TITLE", title)], [], pictures or [])
            data = bytearray(scratch.read_bytes())
            if not md5:
                data[26:42] = bytes(16)
            return bytes(data)

        start_with({"a.flac": flac("Old"), "b.flac": flac("B")}, *encode_takx)
        replace(src / "a.flac", flac("New"))
        compare_with_fresh("a new title: that file is retagged, and the other one skipped", (2, 0, 1, 1, 0), *encode_takx)
        replace(src / "a.flac", (src / "a.flac").read_bytes())
        compare_with_fresh("a new date and nothing else: written again without encoding", (2, 0, 1, 1, 0), *encode_takx)
        replace(src / "a.flac", flac("Newer", make_pcm16_stereo(FRAMES, 78)))
        compare_with_fresh("new audio: converted", (2, 1, 0, 1, 0), *encode_takx)
        replace(src / "a.flac", flac("Newest", make_pcm16_stereo(FRAMES, 78)))
        compare_with_fresh("other options: converted", (2, 2, 0, 0, 0), "-e", "-x", "-p0")
        replace(src / "a.flac", flac("More", make_pcm16_stereo(FRAMES, 78)))
        compare_with_fresh("-overwrite: converted", (2, 2, 0, 0, 0), "-e", "-x", "-p0", "-overwrite")
        replace(src / "a.flac", flac("Most", make_pcm16_stereo(FRAMES, 78)))
        compare_with_fresh("one thread", (2, 0, 1, 1, 0), "-e", "-x", "-p0", "-tn1")
        moved = src.with_name("moved")
        src.rename(moved)
        src = moved
        replace(src / "a.flac", flac("Moved", make_pcm16_stereo(FRAMES, 78)))
        compare_with_fresh("in a folder that was moved", (2, 0, 1, 1, 0), "-e", "-x", "-p0")

        start_with({"a.flac": flac("Old", md5=False)}, *encode_takx)
        replace(src / "a.flac", flac("New", md5=False))
        compare_with_fresh("a .flac without an MD5 is compared sample by sample", (1, 0, 1, 0, 0), *encode_takx)
        start_with({"a.flac": flac("Old")}, *encode_takx, "--no-tags")
        replace(src / "a.flac", flac("New"))
        compare_with_fresh("--no-tags: the copy still has none", (1, 0, 1, 0, 0), *encode_takx, "--no-tags")
        start_with({"a.flac": flac("Old")}, *encode_takx)
        replace(src / "a.flac", flac("New", pictures=[picture(3, 1), picture(4, 2, 12 << 20)]))
        compare_with_fresh("a picture that is too large is named", (1, 0, 1, 0, 0), *encode_takx)
        check("1 embedded picture(s)" in run(*encode_takx, "-overwrite", src, lib).stderr, "and it really is too large")

        # Other sample formats, by way of a .flac file that takc writes.
        for bits, channels in ((8, 1), (24, 2)):
            body = random.Random(bits).randbytes(FRAMES * channels * bits // 8)
            align = channels * bits // 8
            wav = struct.pack("<4sI4s4sIHHIIHH", b"RIFF", 36 + len(body), b"WAVE", b"fmt ", 16, 1, channels, 48000, 48000 * align, align, bits)
            (work / "in.wav").write_bytes(wav + struct.pack("<4sI", b"data", len(body)) + body)
            made = {}
            for title in ("Old", "New"):
                for ext, which in ((".takx", "-x"), (".tak", "-tak")):
                    convert("-e", which, "-p0", "-overwrite", "-tt", f"TITLE={title}", work / "in.wav", work / f"in{ext}")
                    made[title, ext] = (work / f"in{ext}").read_bytes()
                convert("-d", "-f=flac", "-overwrite", work / "in.takx", scratch)
                made[title, ".flac"] = scratch.read_bytes()
            for ext, options in ((".flac", encode_takx), (".flac", encode_tak), (".tak", encode_takx), (".takx", encode_tak), (".takx", decode_flac), (".tak", decode_flac)):
                start_with({f"a{ext}": made["Old", ext]}, *options)
                replace(src / f"a{ext}", made["New", ext])
                compare_with_fresh(f"{bits} bits, {ext} with {' '.join(options[:2])}", (1, 0, 1, 0, 0), *options)

        # The other parts of a .wav file, which .takx and .tak keep.
        def takx_of(title: str, rest: bytes) -> bytes:
            write_wav_16s(work / "in.wav", pcm)
            data = bytearray((work / "in.wav").read_bytes() + rest)
            data[4:8] = (len(data) - 8).to_bytes(4, "little")
            (work / "in.wav").write_bytes(data)
            convert("-e", "-x", "-p0", "-overwrite", "-tt", f"TITLE={title}", work / "in.wav", work / "in.takx")
            return (work / "in.takx").read_bytes()

        chunk = b"cue \x04\x00\x00\x00\x00\x00\x00\x00"
        start_with({"a.takx": takx_of("Old", chunk)}, *encode_tak)
        replace(src / "a.takx", takx_of("New", chunk))
        compare_with_fresh("a .takx with another chunk of a .wav file", (1, 0, 1, 0, 0), *encode_tak)
        replace(src / "a.takx", takx_of("New", b"PEAK" + chunk[4:]))
        r = run(*encode_tak, "-q", src, lib)
        check(parse_counts(r.stdout) == (1, 1, 0, 0, 0), "other chunks and the same audio: converted", output_of(r))

        # =====================================================================
        print("=== 3. Damaged files ===")
        # =====================================================================
        def takx_or_tak(ext: str, title: str) -> bytes:
            write_wav_16s(work / "in.wav", pcm)
            convert("-e", "-x" if ext == ".takx" else "-tak", "-p0", "-md5", "-overwrite", "-tt", f"TITLE={title}", work / "in.wav", work / f"in{ext}")
            return (work / f"in{ext}").read_bytes()

        for ext, options, make in (
            (".flac", encode_takx, flac),
            (".flac", encode_tak, flac),
            (".takx", decode_flac, lambda t: takx_or_tak(".takx", t)),
            (".tak", decode_flac, lambda t: takx_or_tak(".tak", t)),
            (".tak", encode_takx, lambda t: takx_or_tak(".tak", t)),
        ):
            where = f"{ext} with {' '.join(options[:2])}"
            start_with({f"a{ext}": make("Old"), f"b{ext}": make("B")}, *options)
            good = files_in(lib)
            hurt = bytearray(make("New"))
            hurt[FIND_AUDIO[ext](bytes(hurt))] ^= 0x10
            replace(src / f"a{ext}", bytes(hurt))
            r = run(*options, "-q", src, lib)
            check(
                parse_counts(r.stdout) == (2, 0, 0, 1, 1) and r.returncode == 1 and files_in(lib) == good and f"Error [a{ext}]" in r.stderr,
                f"new tags and damaged audio, {where}: an error, and the good copy stays",
                output_of(r),
            )
            replace(src / f"a{ext}", make("New"))
            r = run(*options, "-q", src, lib)
            check(parse_counts(r.stdout) == (2, 0, 1, 1, 0) and r.returncode == 0, "the undamaged file is retagged", output_of(r))

            copy = next(lib.glob("a.*"))
            frames = audio_of(copy)
            replace(src / f"a{ext}", make("Next"))
            flip_byte_in_file(copy, FIND_AUDIO[copy.suffix](copy.read_bytes()), keep_mtime=True)
            r = run(*options, "-q", src, lib)
            check(
                parse_counts(r.stdout) == (2, 1, 0, 1, 0) and audio_of(copy) == frames,
                f"a damaged copy, {where}: made again from the source and not retagged",
                output_of(r),
            )

        # =====================================================================
        print("=== 4. The program ends at any place ===")
        # =====================================================================
        for ext, options, make in ((".flac", encode_takx, flac), (".takx", decode_flac, lambda t: takx_or_tak(".takx", t))):
            old_src = {f"{n}{ext}": make(f"Old {n}") for n in "abc"}
            new_src = {f"{n}{ext}": make(f"New {n}") for n in "abc"}
            start_with(new_src, *options)
            want = files_in(lib)
            places = 0
            for how in ("kill", "interrupt"):
                errors: list[str] = []
                steps = 0
                while how == "kill" or steps < places:
                    start_with(old_src, *options)
                    was = files_in(lib)
                    for file, data in new_src.items():
                        replace(src / file, data)
                    r = run(*options, "-q", src, lib, stop=f"{how}:{steps + 1}")
                    if how == "kill" and r.returncode == 0:
                        break
                    steps += 1
                    where = f"{how} at {steps}: "
                    if r.returncode not in ((STOPPED,) if how == "kill" else (0, 1)):  # 0: too late to stop anything
                        errors.append(where + output_of(r))
                    now = {k: v for k, v in files_in(lib).items() if ".takc_tmp_" not in k}
                    if set(now) != set(was) or any(now[k] not in (was[k], want[k]) for k in was):
                        errors.append(where + "a copy is neither the old nor the new one")
                    if how == "interrupt" and len(files_in(lib)) != len(was):
                        errors.append(where + "a temporary file is left")
                    if {p.name: p.read_bytes() for p in src.iterdir()} != new_src:
                        errors.append(where + "a source has changed")
                    r = run(*options, "-q", src, lib)
                    if r.returncode != 0 or parse_counts(r.stdout)[1] != 0 or {k: v for k, v in files_in(lib).items() if ".takc_tmp_" not in k} != want:
                        errors.append(where + "the next run does not finish: " + output_of(r))
                    r = run("--verify", "--source", src, lib)
                    if r.returncode != 0:
                        errors.append(where + "--verify --source: " + output_of(r))
                places = steps
                check(
                    not errors and steps >= 15,
                    f"{how} at {steps} places, {ext} with {' '.join(options[:2])}: each copy is the old or the new one, and the next run finishes without encoding",
                    "; ".join(errors[:3]),
                )

        # =====================================================================
        print("=== 5. A full disk ===")
        # =====================================================================
        if os.name == "posix":
            import resource

            def limit_file_size() -> None:
                resource.setrlimit(resource.RLIMIT_FSIZE, (40_000, resource.getrlimit(resource.RLIMIT_FSIZE)[1]))

            for ext, options, make in ((".flac", encode_takx, flac), (".flac", encode_tak, flac), (".takx", decode_flac, lambda t: takx_or_tak(".takx", t))):
                start_with({f"a{ext}": make("Old")}, *options)
                good, record = files_in(lib), (lib / RECORD).read_bytes()
                extra = picture(3, 5, 60_000)
                if ext == ".flac":
                    new = flac("New", pictures=[extra])
                else:
                    (work / "big").mkdir(exist_ok=True)
                    (work / "big/a.flac").write_bytes(flac("New", pictures=[extra]))
                    convert("-e", "-x", "-p0", "-overwrite", work / "big/a.flac", work / "big/a.takx")
                    new = (work / "big/a.takx").read_bytes()
                replace(src / f"a{ext}", new)
                # Python ignores SIGXFSZ, and so does a program that it starts this way: writing then fails with an error.
                r = run(*options, "-q", src, lib, preexec_fn=limit_file_size, restore_signals=False)
                check(
                    r.returncode == 1 and parse_counts(r.stdout) == (1, 0, 0, 0, 1) and files_in(lib) == good and (lib / RECORD).read_bytes() == record,
                    f"no room for the new file, {ext} with {' '.join(options[:2])}: an error, and copy and record stay",
                    output_of(r),
                )
                compare_with_fresh("with room it is retagged", (1, 0, 1, 0, 0), *options)

    print(f"\nTotal: {counts['passed']} passed, {counts['failed']} failed")
    return 1 if counts["failed"] else 0


if __name__ == "__main__":
    sys.exit(main())
