#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""End-to-end tests of --copy-others: lossy music, covers, cue sheets, logs and playlists reach the library unchanged, a
second run copies none of them again, and a copy that somebody edited stays.

Works with an unpacked packaged takc: pass `--takc <path>` or set `TAKC_BIN`. Needs only the Python standard library.
"""
from __future__ import annotations

import argparse
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from test_folder_convert import make_minimal_png, make_pcm16_stereo, resolve_takc, write_wav_16s
from test_folder_source import RECORD, flip_byte_in_file

STOPPED = 99  # exit code of a program that TAKC_TEST_STOP ended
OPTIONS = ("-e", "-x", "-p0", "--copy-others")


def lossy_file(ext: str, seed: int, size: int = 9000, title: str = "Old") -> bytes:
    """Only the start matters: takc copies these files and never decodes them."""
    audio = random.Random(seed).randbytes(size)
    if ext == ".mp3":
        frame = b"TIT2" + bytes((0, 0, 0, 2 + len(title), 0, 0, 3)) + title.encode() + b"\0"
        return b"ID3\x04\0\0" + bytes((0, 0, len(frame) >> 7, len(frame) & 0x7F)) + frame + b"\xff\xfb\x90\x00" + audio
    if ext == ".aac":
        return b"\xff\xf1" + audio
    return b"OggS" + audio


def ogg_page(number: int, packets: list[bytes]) -> bytes:
    sizes = b"".join(bytes([255] * (len(p) // 255) + [len(p) % 255]) for p in packets)
    head = b"OggS\0" + bytes([2 if number == 0 else 0]) + bytes(8) + b"takx" + number.to_bytes(4, "little")
    page = head + bytes(4) + bytes([len(sizes)]) + sizes + b"".join(packets)
    crc = 0
    for byte in page:
        crc ^= byte << 24
        for _ in range(8):
            crc = (crc << 1 ^ 0x04C11DB7 if crc & 0x80000000 else crc << 1) & 0xFFFFFFFF
    return page[:22] + crc.to_bytes(4, "little") + page[26:]


def opus_file(title: str, seed: int = 1) -> tuple[bytes, int]:
    """An .opus file with one comment, and where its audio begins."""
    comment = f"TITLE={title}".encode()
    tags = b"OpusTags" + (4).to_bytes(4, "little") + b"takx" + (1).to_bytes(4, "little") + len(comment).to_bytes(4, "little") + comment
    start = ogg_page(0, [b"OpusHead" + bytes((1, 2, 56, 1, 0x80, 0xBB, 0, 0, 0, 0, 0))]) + ogg_page(1, [tags])
    noise = random.Random(seed)
    return start + b"".join(ogg_page(n, [noise.randbytes(300) for _ in range(10)]) for n in range(2, 5)), len(start)


def text_file(ext: str, seed: int) -> bytes:
    return f"{ext} {seed}\r\nLine 2: für Élise\n".encode() * (seed % 5)  # some are empty


def mixed_files() -> dict[str, bytes]:
    files: dict[str, bytes] = {}
    kinds = ((".mp3", 40), (".aac", 20), (".ogg", 20), (".opus", 20), (".jpg", 20), (".PNG", 10), (".cue", 10), (".log", 10), (".m3u", 5), (".m3u8", 5))
    for ext, count in kinds:
        for i in range(count):
            data = lossy_file(ext, i) if ext in (".mp3", ".aac", ".ogg", ".opus") else make_minimal_png(4, 4, i) if ext in (".jpg", ".PNG") else text_file(ext, i)
            files[f"Album {i % 4} é/{'CD 1/' if i % 3 else ''}{ext[1:]} {i:02d} $a & b{ext}"] = data
    return files


def files_in(root: Path) -> dict[str, bytes]:
    return {p.relative_to(root).as_posix(): p.read_bytes() for p in root.rglob("*") if p.is_file() and p.name != RECORD}


def parse_counts(stdout: str) -> tuple[int, int, int, int, int]:
    """total, converted, copied, skipped, failed"""
    m = re.search(r"^Files: (\d+) total \((\d+) (?:converted|to convert), (?:(\d+) (?:copied|to copy), )?(\d+) (?:skipped|to skip), (\d+) (?:failed|to fail)\)$", stdout, re.M)
    assert m, f"no summary in {stdout!r}"
    return tuple(int(g or 0) for g in m.groups())  # type: ignore[return-value]


def main() -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    parser = argparse.ArgumentParser()
    parser.add_argument("--takc", default=None)
    args = parser.parse_args()
    takc = os.path.abspath(resolve_takc(args.takc))
    if not os.path.exists(takc):
        print(f"[FAIL] takc binary not found: {takc}")
        return 1

    counts = {"passed": 0, "failed": 0}

    def check(cond: bool, label: str, detail: str = "") -> None:
        counts["passed" if cond else "failed"] += 1
        print(f"  [{'PASS' if cond else 'FAIL'}] {label}" + (f" ({detail})" if detail and not cond else ""))

    def run(*cli_args: object, stop: str = "", **how: object) -> subprocess.CompletedProcess[str]:
        env = {**os.environ, **({"TAKC_TEST_STOP": stop} if stop else {})}
        if "preexec_fn" in how:
            env["LLVM_PROFILE_FILE"] = os.devnull  # with a limit for the size of files, the profile would be cut off
        return subprocess.run([takc, *map(str, cli_args)], stdin=subprocess.DEVNULL, capture_output=True, text=True, encoding="utf-8", errors="replace", env=env, **how)

    def output_of(r: subprocess.CompletedProcess[str]) -> str:
        return f"rc={r.returncode}, out={r.stdout[-700:]!r}, err={r.stderr[-400:]!r}"

    with tempfile.TemporaryDirectory(prefix="takx_copy_") as td:
        work = Path(td)
        dates = iter(range(1, 1_000_000))

        def replace(path: Path, data: bytes) -> None:
            """Writes a file with a date of its own, whatever the clock of the file system resolves."""
            path.write_bytes(data)
            st = path.stat()
            os.utime(path, ns=(st.st_atime_ns, st.st_mtime_ns + next(dates) * 1_000_000_000))

        # =====================================================================
        print("=== 1. A mixed folder with 200 files ===")
        # =====================================================================
        src, lib = work / "Müsic", work / "Library"
        others = mixed_files()
        wavs = {f"Album {i % 4} é/song {i:02d}.wav": make_pcm16_stereo(1500, i) for i in range(40)}
        for name, data in others.items():
            (src / name).parent.mkdir(parents=True, exist_ok=True)
            (src / name).write_bytes(data)
        for name, pcm in wavs.items():
            write_wav_16s(src / name, pcm)
        for i in range(3):
            (src / f"notes {i}.txt").write_text("not music", "utf-8")
        before = files_in(src)
        check(len(others) + len(wavs) == 200, "the folder has 200 files that takc takes")

        r = run(*OPTIONS, "--dry-run", src, lib)
        check(
            r.returncode == 0 and parse_counts(r.stdout) == (200, 40, 160, 0, 0) and r.stdout.count("Would copy: ") == 160 and not lib.exists(),
            "--dry-run names the files to copy and writes nothing",
            output_of(r),
        )
        r = run(*OPTIONS, src, lib)
        got = files_in(lib)
        check(r.returncode == 0 and parse_counts(r.stdout) == (200, 40, 160, 0, 0), "40 files are converted and 160 copied", output_of(r))
        check({k: v for k, v in got.items() if not k.endswith(".takx")} == others, "all copies are byte for byte the same, and have the same names")
        check(r.stdout.splitlines()[-1] == "Left out: 3", "the last line says that three files were left out", output_of(r))
        check(files_in(src) == before, "the source folder is as it was")

        stamps = {p: p.stat().st_mtime_ns for p in lib.rglob("*") if p.is_file()}
        r = run(*OPTIONS, src, lib)
        check(
            r.returncode == 0 and parse_counts(r.stdout) == (200, 0, 0, 200, 0) and {p: p.stat().st_mtime_ns for p in stamps} == stamps,
            "a second run copies none",
            output_of(r),
        )
        r = run("--verify", lib)
        check(r.returncode == 0 and "Files: 200 total (200 verified, 0 failed)" in r.stdout, "--verify checks the copies too", output_of(r))
        r = run("--verify", "--source", src, lib)
        check(r.returncode == 0, "--verify --source finds all of them unchanged", output_of(r))
        moved = work / "moved"
        src.rename(moved)
        r = run(*OPTIONS, moved, lib)
        check(r.returncode == 0 and parse_counts(r.stdout) == (200, 0, 0, 200, 0), "and none after the source folder was moved", output_of(r))

        # =====================================================================
        print("=== 2. Without the option ===")
        # =====================================================================
        src, lib = work / "small", work / "small library"
        src.mkdir()

        def start_with(files: dict[str, bytes], *options: object) -> None:
            for root in (src, lib):
                shutil.rmtree(root, ignore_errors=True)
            for name, data in files.items():
                (src / name).parent.mkdir(parents=True, exist_ok=True)
                replace(src / name, data)
            if options:
                r = run(*options, "-q", src, lib)
                assert r.returncode == 0, output_of(r)

        write_wav_16s(work / "tone.wav", make_pcm16_stereo(1500, 1))
        wav = (work / "tone.wav").read_bytes()
        cover = make_minimal_png(4, 4, 7)
        start_with({"a.wav": wav, "cover.jpg": cover, "a.cue": b"x", "notes.txt": b"x"})
        r = run("-e", "-x", "-p0", src, lib)
        check(r.returncode == 0 and r.stdout.splitlines()[-1] == "Left out: 3 (--copy-others copies 2 of them)" and set(files_in(lib)) == {"a.takx"}, "a line at the end says what was left out", output_of(r))
        r = run("-e", "-x", "-p0", src, src)
        check(r.returncode == 0 and "Left out" not in r.stdout, "in a folder that is also the library, nothing is left out", output_of(r))
        start_with({"a.wav": wav})
        r = run("-e", "-x", "-p0", src, lib)
        check(r.returncode == 0 and "Left out" not in r.stdout and "Lossy" not in r.stdout, "there is no such line when there is nothing to say", output_of(r))
        ffmpeg = shutil.which("ffmpeg")
        if ffmpeg and "libmp3lame" in subprocess.run([ffmpeg, "-hide_banner", "-encoders"], capture_output=True, text=True).stdout:
            subprocess.run([ffmpeg, "-v", "error", "-y", "-i", work / "tone.wav", work / "tone.mp3"], check=True, stdin=subprocess.DEVNULL)
            mp3 = (work / "tone.mp3").read_bytes()
            start_with({"a.mp3": mp3, "b.wav": wav})
            r = run("-e", "-x", "-p0", "--dry-run", src, lib)
            check("Lossy files to convert: 1 (--copy-others copies them instead)" in r.stdout, "--dry-run counts the lossy files", output_of(r))
            r = run("-e", "-x", "-p0", src, lib)
            check(
                r.returncode == 0 and r.stdout.splitlines()[-1] == "Lossy files converted: 1 (--copy-others copies them instead)" and set(files_in(lib)) == {"a.takx", "b.takx"},
                "a line at the end says how many lossy files were converted",
                output_of(r),
            )
            r = run(*OPTIONS, src, lib)
            check(
                r.returncode == 0 and parse_counts(r.stdout) == (2, 0, 1, 1, 0) and set(files_in(lib)) == {"a.takx", "b.takx", "a.mp3"} and "Source is gone" not in r.stdout,
                "with the option later, the file is copied, and what was made from it stays",
                output_of(r),
            )
        else:
            print("  [SKIP] FFmpeg with libmp3lame is not installed")

        for options, words in (
            ((*OPTIONS, src), "--copy-others needs an output folder"),
            ((*OPTIONS, src, src), "--copy-others needs an output folder"),
            (("-e", "-x", "--copy-others", work / "tone.wav", work / "tone.takx"), "--copy-others needs"),
            (("--verify", "--copy-others", src), "--copy-others"),
        ):
            r = run(*options)
            check(r.returncode != 0 and words in r.stderr, f"refused: {' '.join(str(o) if isinstance(o, str) else o.name for o in options)}", output_of(r))

        # =====================================================================
        print("=== 3. Changed files ===")
        # =====================================================================
        base = {"a.wav": wav, "b.mp3": lossy_file(".mp3", 1), "cover.jpg": cover, "a.log": b"log"}
        start_with(base, *OPTIONS)
        for name, edited in (("b.mp3", lossy_file(".mp3", 1, title="New")), ("cover.jpg", cover + b"more")):
            replace(lib / name, edited)
            r = run(*OPTIONS, "-q", src, lib)
            check(
                r.returncode == 1 and parse_counts(r.stdout) == (4, 0, 0, 3, 1) and (lib / name).read_bytes() == edited and "was changed after takc wrote it; pass -overwrite" in r.stderr,
                f"an edited copy, {name}: an error, and it stays",
                output_of(r),
            )
            r = run("--verify", lib)
            check(r.returncode == 0 and f"'{name}' was changed after takc copied it" in r.stderr, "--verify says that it cannot check it", output_of(r))
            replace(src / name, base[name] + b"newer")
            r = run(*OPTIONS, "-q", src, lib)
            check(r.returncode == 1 and (lib / name).read_bytes() == edited, "it also stays when the source is new", output_of(r))
            r = run(*OPTIONS, "-q", "-overwrite", src, lib)
            check(r.returncode == 0 and (lib / name).read_bytes() == base[name] + b"newer", "with -overwrite it is replaced", output_of(r))
        start_with(base)
        lib.mkdir()
        (lib / "cover.jpg").write_bytes(b"mine")
        r = run(*OPTIONS, "-q", src, lib)
        check(r.returncode == 1 and (lib / "cover.jpg").read_bytes() == b"mine" and parse_counts(r.stdout) == (4, 1, 2, 0, 1), "a file that takc did not write stays", output_of(r))

        start_with(base, *OPTIONS)
        for name, new, label in (
            ("b.mp3", lossy_file(".mp3", 1, title="New"), "a new title of the same length"),
            ("b.mp3", lossy_file(".mp3", 1, title="Newer"), "a longer title"),
            ("b.mp3", lossy_file(".mp3", 2, title="Newer"), "other audio"),
            ("cover.jpg", cover[:-1] + b"\x01", "a cover with one other byte"),
            ("a.log", b"", "an empty log"),
        ):
            replace(src / name, new)
            r = run(*OPTIONS, "-q", src, lib)
            check(r.returncode == 0 and parse_counts(r.stdout) == (4, 0, 1, 3, 0) and (lib / name).read_bytes() == new, f"{label}: copied again", output_of(r))

        # A tag at the end, edited without a change of its size
        items = b"\x05\0\0\0\0\0\0\0Title\0First"
        head, footer, bare = (b"APETAGEX" + b"".join(n.to_bytes(4, "little") for n in (2000, len(items) + 32, 1, flags)) + bytes(8) for flags in (0xA0000000, 0x80000000, 0))
        id3v1 = b"TAG" + b"First".ljust(125, b"\0")
        for label, tail in (("APE tag", head + items + footer), ("APE tag without a header", items + bare), ("ID3v1 tag", id3v1), ("APE and ID3v1 tag", items + bare + id3v1)):
            start_with({"b.mp3": lossy_file(".mp3", 1) + tail}, *OPTIONS)
            new = lossy_file(".mp3", 1) + tail.replace(b"First", b"Other")
            replace(src / "b.mp3", new)
            r = run(*OPTIONS, "-q", src, lib)
            check(r.returncode == 0 and (lib / "b.mp3").read_bytes() == new, f"a new title in the {label}: copied again", output_of(r))
            flip_byte_in_file(src / "b.mp3", len(new) - len(tail) - 1, keep_mtime=False)
            r = run(*OPTIONS, "-q", src, lib)
            check(r.returncode == 1 and (lib / "b.mp3").read_bytes() == new, f"damage just before the {label}: the good copy stays", output_of(r))

        start_with(base, *OPTIONS)
        flip_byte_in_file(src / "b.mp3", 10 + base["b.mp3"][9], keep_mtime=False)
        r = run(*OPTIONS, "-q", src, lib)
        check(r.returncode == 1 and (lib / "b.mp3").read_bytes() == base["b.mp3"], "damage to the first byte behind the ID3v2 tag: the good copy stays", output_of(r))

        old, audio = opus_file("Take One of Ten")
        new = opus_file("Take Two of Ten")[0]
        for name in ("b.opus", "b.ogg"):
            start_with({name: old}, *OPTIONS)
            replace(src / name, new)
            r = run(*OPTIONS, "-q", src, lib)
            check(r.returncode == 0 and (lib / name).read_bytes() == new, f"a new title of the same length, {name}: copied again", output_of(r))
            flip_byte_in_file(src / name, audio, keep_mtime=False)
            r = run(*OPTIONS, "-q", src, lib)
            check(r.returncode == 1 and (lib / name).read_bytes() == new, f"damage just behind the tags of {name}: the good copy stays", output_of(r))

        for keep_date in (True, False):
            start_with(base, *OPTIONS)
            flip_byte_in_file(src / "b.mp3", 5000, keep_mtime=keep_date)
            r = run(*OPTIONS, "-q", *(("-p1",) if keep_date else ()), src, lib)
            how = "the same date" if keep_date else "a new date"
            check((lib / "b.mp3").read_bytes() == base["b.mp3"], f"a damaged original with {how}: the good copy stays", output_of(r))
            if not keep_date:
                check(r.returncode == 1 and "differ from its copy" in r.stderr, "and the error says why", output_of(r))
            r = run("--verify", "--source", src, lib)
            check(r.returncode == 1 and "b.mp3" in r.stdout and "is an unchanged copy" in r.stdout, "--verify --source names the damaged file and its copy", output_of(r))
        start_with(base, *OPTIONS)
        flip_byte_in_file(lib / "b.mp3", 5000, keep_mtime=True)
        r = run("--verify", lib)
        check(r.returncode == 1 and "b.mp3" in r.stderr and "(3 verified, 1 failed)" in r.stdout, "--verify finds a damaged copy", output_of(r))

        # =====================================================================
        print("=== 4. --prune ===")
        # =====================================================================
        start_with({**base, "c.ogg": lossy_file(".ogg", 3), "d.opus": lossy_file(".opus", 4), "e.aac": lossy_file(".aac", 5)}, *OPTIONS)
        (src / "Disc 2").mkdir()
        (src / "c.ogg").rename(src / "Disc 2/renamed.ogg")
        (src / "d.opus").unlink()
        (src / "e.aac").unlink()
        replace(lib / "e.aac", b"edited")
        r = run(*OPTIONS, "--prune", src, lib)
        now = files_in(lib)
        check(
            "c.ogg" not in now and now.get("Disc 2/renamed.ogg") == lossy_file(".ogg", 3) and "d.opus" not in now and now.get("e.aac") == b"edited" and "Pruned: 1 moved, 1 deleted, 1 kept" in r.stdout,
            "a renamed file is renamed in the library, a deleted one is deleted, and an edited copy stays",
            output_of(r),
        )
        check(parse_counts(r.stdout) == (5, 0, 0, 5, 0), "and nothing is copied again", output_of(r))
        r = run("-e", "-x", "-p0", "--prune", src, lib)
        # The lossy files are converted now, which fails because they are not real ones.
        check(files_in(lib) == now and "0 moved, 0 deleted" in r.stdout, "without --copy-others the copies stay, because their sources are there", output_of(r))

        # =====================================================================
        print("=== 5. Back to .flac ===")
        # =====================================================================
        start_with(base, *OPTIONS)
        out = work / "flac"
        r = run("-d", "-f=flac", "--copy-others", lib, out)
        check(
            r.returncode == 0 and parse_counts(r.stdout) == (4, 1, 3, 0, 0) and {k: v for k, v in files_in(out).items() if k != "a.flac"} == {k: v for k, v in base.items() if k != "a.wav"} and "Left out" not in r.stdout,
            "-d copies them too, and the record of the library is no file that is left out",
            output_of(r),
        )
        r = run("-d", "-f=flac", "--copy-others", lib, out)
        check(r.returncode == 0 and parse_counts(r.stdout) == (4, 0, 0, 4, 0), "a second run copies none", output_of(r))

        # =====================================================================
        print("=== 6. The program ends at any place ===")
        # =====================================================================
        old = {f"{n}{ext}": lossy_file(ext, i, title="Old") for i, (n, ext) in enumerate((("a", ".mp3"), ("b", ".ogg")))} | {"c.jpg": cover}
        new = {k: v + b"longer" for k, v in old.items()}
        for label, first, then, options in (
            ("first run", {}, old, OPTIONS),
            ("new versions", old, new, OPTIONS),
            ("renamed files", old, {f"x/{k}": v for k, v in old.items()}, (*OPTIONS, "--prune")),
        ):
            places = 0
            for how in ("kill", "interrupt"):
                errors: list[str] = []
                steps = 0
                while how == "kill" or steps < places:
                    start_with(first, *(OPTIONS if first else ()))
                    shutil.rmtree(src, ignore_errors=True)
                    for name, data in then.items():
                        (src / name).parent.mkdir(parents=True, exist_ok=True)
                        replace(src / name, data)
                    r = run(*options, "-q", src, lib, stop=f"{how}:{steps + 1}")
                    if how == "kill" and r.returncode == 0:
                        break
                    steps += 1
                    where = f"{how} at {steps}: "
                    if r.returncode not in ((STOPPED,) if how == "kill" else (0, 1)):  # 0: too late to stop anything
                        errors.append(where + output_of(r))
                    whole = (*first.values(), *then.values())
                    there = {k: v for k, v in files_in(lib).items() if ".takc_tmp_" not in k} if lib.exists() else {}
                    if any(v not in whole for v in there.values()) or not set(there.values()) >= {v for v in first.values() if v in then.values()}:
                        errors.append(where + f"a copy is damaged or gone: {sorted(there)}")
                    if how == "interrupt" and lib.exists() and any(".takc_tmp_" in k for k in files_in(lib)):
                        errors.append(where + "a temporary file is left")
                    if files_in(src) != then:
                        errors.append(where + "a source has changed")
                    r = run(*options, "-q", src, lib)
                    if r.returncode != 0 or {k: v for k, v in files_in(lib).items() if ".takc_tmp_" not in k} != then:
                        errors.append(where + "the next run does not finish: " + output_of(r))
                    r = run("--verify", "--source", src, lib)
                    if r.returncode != 0:
                        errors.append(where + "--verify --source: " + output_of(r))
                places = steps
                check(not errors and steps >= 12, f"{how} at {steps} places, {label}: no copy is damaged or lost, and the next run finishes", "; ".join(errors[:3]))

        # =====================================================================
        print("=== 7. A full disk ===")
        # =====================================================================
        if os.name == "posix":
            import resource

            def limit_file_size() -> None:
                resource.setrlimit(resource.RLIMIT_FSIZE, (40_000, resource.getrlimit(resource.RLIMIT_FSIZE)[1]))

            start_with(base, *OPTIONS)
            good, record = files_in(lib), (lib / RECORD).read_bytes()
            big = lossy_file(".mp3", 9, size=100_000)
            replace(src / "b.mp3", big)
            # Python ignores SIGXFSZ, and so does a program that it starts this way: writing then fails with an error.
            r = run(*OPTIONS, "-q", src, lib, preexec_fn=limit_file_size, restore_signals=False)
            check(
                r.returncode == 1 and parse_counts(r.stdout) == (4, 0, 0, 3, 1) and files_in(lib) == good and (lib / RECORD).read_bytes() == record,
                "no room for the new file: an error, and copy and record stay",
                output_of(r),
            )
            r = run(*OPTIONS, "-q", src, lib)
            check(r.returncode == 0 and (lib / "b.mp3").read_bytes() == big, "with room it is copied", output_of(r))

    print(f"\nTotal: {counts['passed']} passed, {counts['failed']} failed")
    return 1 if counts["failed"] else 0


if __name__ == "__main__":
    sys.exit(main())
