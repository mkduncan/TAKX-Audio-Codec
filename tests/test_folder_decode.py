#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""End-to-end tests of a folder of .takx/.tak files converted back to .flac or .wav, and of --dry-run.

Works with a packaged takc: pass `--takc <path>` or set `TAKC_BIN`. Needs only the standard library. Where the
reference `flac` program is installed, it checks every FLAC file too.
"""
from __future__ import annotations

import argparse
import contextlib
import hashlib
import os
import random
import re
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from test_flac_cuesheet import build_cuesheet_block, extract_flac_blocks, write_flac_with_blocks
from test_folder_convert import (
    build_picture_block,
    make_minimal_png,
    make_pcm16_stereo,
    parse_summary,
    read_wav_pcm,
    resolve_takc,
    write_aiff_16s,
    write_au_16s,
    write_caf_16s,
    write_wav_16s,
)

SUBDIRS = ["日本語/アルバム一", "Cafe_Été/Disque_1", "Кириллица/Треки", "Ελληνικά/Μουσική", "Album_Ü_ñ/CD_02"]
PER_FORMAT = 40  # of each of the five formats: 200 files


def write_wav(path: Path, pcm: bytes, fmt_tag: int, channels: int, bits: int, rate: int = 44100) -> None:
    align = channels * bits // 8
    path.write_bytes(
        struct.pack("<4sI4s4sIHHIIHH", b"RIFF", 36 + len(pcm), b"WAVE", b"fmt ", 16, fmt_tag, channels, rate, rate * align, align, bits)
        + struct.pack("<4sI", b"data", len(pcm))
        + pcm
    )


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def flac_audio_md5(path: Path) -> bytes:
    return path.read_bytes()[26:42]


def parse_dry_summary(text: str) -> tuple[int, int, int, int]:
    m = re.search(r"^Files: (\d+) total \((\d+) to convert, (\d+) to skip, (\d+) to fail\)$", text, re.M)
    if not m or not text.rstrip().endswith("Dry run: nothing was written."):
        raise AssertionError(f"Missing dry-run summary in stdout:\n{text}")
    return tuple(int(g) for g in m.groups())  # type: ignore[return-value]


def failed_names(stderr: str) -> list[str]:
    return sorted(re.findall(r"^Error \[(.+?)\]: ", stderr, re.M))


def snapshot(root: Path) -> dict[str, tuple[int, int]]:
    return {str(p.relative_to(root)): (p.stat().st_size if p.is_file() else -1, p.stat().st_mtime_ns) for p in root.rglob("*")}


def main() -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser()
    parser.add_argument("--takc", default=None)
    takc = os.path.abspath(resolve_takc(parser.parse_args().takc))
    if not os.path.exists(takc):
        print(f"[FAIL] takc binary not found: {takc}")
        return 1

    counts = {"passed": 0, "failed": 0}

    def check(cond: bool, label: str, detail: str = "") -> None:
        counts["passed" if cond else "failed"] += 1
        print(f"  [{'PASS' if cond else 'FAIL'}] {label}" + (f" ({detail})" if detail and not cond else ""))

    with tempfile.TemporaryDirectory(prefix="takx_folder_back_") as tmp_str:
        tmp = Path(tmp_str)
        work = tmp / "work"
        scratch = tmp / "scratch"  # where takc keeps its temporary files
        work.mkdir()
        scratch.mkdir()
        env = {**os.environ, "TMPDIR": str(scratch), "TMP": str(scratch), "TEMP": str(scratch)}

        def run(*args: object) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [takc, *map(str, args)],
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                env=env,
            )

        def convert(label: str, expected: tuple[int, int, int, int], *args: object) -> subprocess.CompletedProcess[str]:
            """The dry run first, then the real run: same counts, same failures, and the dry run writes nothing."""
            before = snapshot(work)
            dry = run(*args, "--dry-run")
            untouched = snapshot(work) == before
            real = run(*args)
            dry_counts = parse_dry_summary(dry.stdout)
            real_counts = parse_summary(real.stdout)[:4]
            check(
                real_counts == expected and real.returncode == (1 if expected[3] else 0),
                f"{label}: {expected[1]} converted, {expected[2]} skipped, {expected[3]} failed",
                f"got {real_counts}, rc={real.returncode}, stderr={real.stderr.strip()[:300]!r}",
            )
            check(
                untouched
                and dry_counts == real_counts
                and dry.returncode == real.returncode
                and failed_names(dry.stderr) == failed_names(real.stderr)
                and len(re.findall(r"^Would convert: ", dry.stdout, re.M)) == dry_counts[1],
                f"{label}: --dry-run says the same and writes nothing",
                f"untouched={untouched}, dry={dry_counts}, rc={dry.returncode}, stderr={dry.stderr.strip()[:300]!r}",
            )
            return real

        print(f"=== 1. {5 * PER_FORMAT} files to .takx and back ===")
        music = work / "music"
        library = work / "library"
        writers = [(".wav", write_wav_16s), (".flac", None), (".aiff", write_aiff_16s), (".caf", write_caf_16s), (".au", write_au_16s)]
        pcm_of: dict[Path, bytes] = {}
        meta_of: dict[Path, tuple[list[tuple[str, str]], list[bytes], list[bytes]]] = {}
        for idx in range(5 * PER_FORMAT):
            ext, writer = writers[idx // PER_FORMAT]
            rel = Path(SUBDIRS[idx % 5]) / f"Stück №{idx:03d}{ext}"
            (music / rel).parent.mkdir(parents=True, exist_ok=True)
            pcm = make_pcm16_stereo(2048 + (idx % 4) * 256, idx + 1)
            pcm_of[rel.with_suffix("")] = pcm
            if writer is not None:
                writer(music / rel, pcm)
                meta_of[rel.with_suffix("")] = ([], [], [])
                continue
            tags = [("ALBUM", f"アルバム {idx % 5}"), ("ARTIST", f"Künstler {idx}"), ("ARTIST", "Gast"), ("TITLE", f"Lied {idx}")]
            pics = [
                build_picture_block(kind, "image/png", f"Bild {kind}", 2, 2, 24, 0, make_minimal_png(2, 2, seed=idx + kind))
                for kind in (3, 4)
            ]
            cues = [build_cuesheet_block(len(pcm) // 4)] if idx % 4 == 0 else []
            write_flac_with_blocks(music / rel, pcm, tags, cues, pics)
            meta_of[rel.with_suffix("")] = (tags, cues, pics)
        total = len(pcm_of)

        convert("music -> .takx", (total, total, 0, 0), "-e", "-x", "-p1", music, library)
        convert("music -> .takx, second run", (total, 0, total, 0), "-e", "-x", "-p1", music, library)
        state_lines = (library / ".takc_state.tsv").read_text(encoding="utf-8").splitlines()
        check(
            [ln.count("\t") for ln in state_lines[1:]] == [11, 8] * total,
            "the record of a library keeps the form that takc 2.13.0 reads, and has a line that it skips before each",
        )

        flacs = work / "flacs"
        r = convert(".takx -> .flac", (total, total, 0, 0), "-d", "-f=flac", library, flacs)
        check(r.stderr == "", "no warning: .flac holds everything", r.stderr[:200])
        convert(".takx -> .flac, second run", (total, 0, total, 0), "-d", "-f=flac", library, flacs)
        bad_audio = [str(s) for s, pcm in pcm_of.items() if flac_audio_md5(flacs / f"{s}.flac") != hashlib.md5(pcm).digest()]
        check(not bad_audio, f"all {total} .flac files declare the audio MD5 of their original", str(bad_audio[:3]))
        bad_meta = []
        for stem, (tags, cues, pics) in meta_of.items():
            got_tags, got_cues, got_pics = extract_flac_blocks(flacs / f"{stem}.flac")
            if sorted(got_tags) != sorted(tags) or got_cues != cues or got_pics != pics:
                bad_meta.append(str(stem))
        check(not bad_meta, f"tags, cue sheets and pictures of all {total} files are the original ones", str(bad_meta[:3]))
        flac_bin = shutil.which("flac")
        if flac_bin:
            r_flac = subprocess.run([flac_bin, "--test", "--silent", *map(str, sorted(flacs.rglob("*.flac")))], capture_output=True)
            check(r_flac.returncode == 0, f"the reference flac program decodes all {total} files", repr(r_flac.stderr[:300]))
        else:
            print("  [SKIP] the reference flac program is not installed")

        wavs = work / "wavs"
        r = convert(".takx -> .wav (default)", (total, total, 0, 0), "-d", library, wavs)
        check(f"Warning: {PER_FORMAT} file(s) have tags" in r.stderr, "a warning counts the files whose tags .wav cannot hold", r.stderr[:200])
        convert(".takx -> .wav, second run", (total, 0, total, 0), "-d", library, wavs)
        bad_audio = [str(s) for s, pcm in pcm_of.items() if sha(read_wav_pcm(wavs / f"{s}.wav")) != sha(pcm)]
        check(not bad_audio, f"the audio of all {total} .wav files is the original one", str(bad_audio[:3]))
        originals = sorted(music.rglob("*.wav"))
        same_files = sum(p.read_bytes() == (wavs / p.relative_to(music)).read_bytes() for p in originals)
        check(len(originals) == PER_FORMAT and same_files == PER_FORMAT, "files that were .wav are restored byte for byte", f"{same_files}")

        # The frames of the .flac files hold that audio too, not only their headers.
        convert(".flac -> .takx again", (total, total, 0, 0), "-e", "-x", "-p0", flacs, work / "again")
        convert(".takx -> .wav again", (total, total, 0, 0), "-d", "--no-tags", work / "again", work / "again_wav")
        bad_audio = [str(s) for s, pcm in pcm_of.items() if sha(read_wav_pcm(work / "again_wav" / f"{s}.wav")) != sha(pcm)]
        check(not bad_audio, f"all {total} .flac files decode to the original audio", str(bad_audio[:3]))

        print("\n=== 2. The same rules in both directions ===")
        for args, src_ext, out_ext in ((["-e", "-x", "-p0"], ".wav", ".takx"), (["-d", "-f=flac"], ".takx", ".flac")):
            way = f"{src_ext} -> {out_ext}"
            src = work / f"rules{src_ext}"
            out = work / f"rules_out{out_ext}"
            src.mkdir()

            def write_source(name: str, seed: int) -> None:
                if src_ext == ".wav":
                    write_wav_16s(src / f"{name}.wav", make_pcm16_stereo(3000 + seed, seed))
                    return
                wav = tmp / "source.wav"
                write_wav_16s(wav, make_pcm16_stereo(3000 + seed, seed))
                if run("-e", "-x", "-p0", "-q", "-overwrite", wav, src / f"{name}{src_ext}").returncode != 0:
                    raise AssertionError("cannot make a .takx source")

            for i in range(4):
                write_source(f"song{i}", 10 + i)
            convert(f"{way}: first run", (4, 4, 0, 0), *args, src, out)
            write_source("song1", 20)
            write_source("new", 21)
            (out / f"song3{out_ext}").unlink()
            convert(f"{way}: changed, new and deleted files", (5, 3, 2, 0), *args, src, out)
            convert(f"{way}: other options", (5, 5, 0, 0), *args, "-tt", "GENRE=Jazz", src, out)

            shutil.move(src, work / f"moved{src_ext}")
            shutil.move(out, work / f"moved_out{out_ext}")
            src, out = work / f"moved{src_ext}", work / f"moved_out{out_ext}"
            convert(f"{way}: both folders moved", (5, 0, 5, 0), *args, "-tt", "GENRE=Jazz", src, out)

            # A file that takc did not write stays, also when it is newer than the source.
            write_source("other", 22)
            own = out / f"other{out_ext}"
            own.write_bytes(b"not written by takc")
            r = convert(f"{way}: a file that takc did not write", (6, 0, 5, 1), *args, "-tt", "GENRE=Jazz", src, out)
            check("not tracked" in r.stderr and own.read_bytes() == b"not written by takc", f"{way}: it is named and left alone")
            convert(f"{way}: the same with -overwrite", (6, 6, 0, 0), *args, "-tt", "GENRE=Jazz", "-overwrite", src, out)
            check(own.read_bytes()[:4] in (b"fLaC", b"TKX2"), f"{way}: -overwrite replaces it")

            # Two sources for one output, and two names that only the file system treats as one.
            for name in ("twice.tak", "twice.takx") if out_ext == ".flac" else ("twice.wav", "twice.aiff"):
                shutil.copyfile(src / f"song0{src_ext}", src / name)
            r = convert(f"{way}: two sources for one output", (8, 0, 6, 2), *args, "-tt", "GENRE=Jazz", src, out)
            check(r.stderr.count("collision") == 2, f"{way}: both are named")

            case_src = work / f"case{src_ext}"
            case_src.mkdir()
            other_ext = ".tak" if out_ext == ".flac" else ".rf64"
            shutil.copyfile(src / f"song0{src_ext}", case_src / f"\u00c4rger{src_ext}")
            shutil.copyfile(src / f"song1{src_ext}", case_src / f"\u00e4rger{other_ext}")
            one_name = (case_src / f"\u00e4rger{src_ext}").exists()
            expected = (2, 1, 0, 1) if one_name else (2, 2, 0, 0)
            convert(f"{way}: names that differ in case (one file: {one_name})", expected, *args, case_src, work / f"case_out{out_ext}")
            expected = (2, 0, 1, 1) if one_name else (2, 0, 2, 0)
            convert(f"{way}: the same, second run", expected, *args, case_src, work / f"case_out{out_ext}")

        print("\n=== 3. Outputs that were edited or copied ===")
        ed_src = work / "moved.takx"
        ed_out = work / "edited"
        for name in ("twice.tak", "twice.takx", "other.takx", "new.takx"):
            (ed_src / name).unlink()
        convert("four files", (4, 4, 0, 0), "-d", "-f=flac", ed_src, ed_out)
        later = time.time() + 60
        edited = ed_out / "song2.flac"
        data = bytearray(edited.read_bytes())
        data[-1] ^= 0xFF
        edited.write_bytes(bytes(data))  # same size
        os.utime(edited, (later, later))
        os.utime(ed_out / "song3.flac", (later, later))  # same content, as after a plain copy
        r = convert("one edited, one copied", (4, 0, 3, 1), "-d", "-f=flac", ed_src, ed_out)
        check("song2.flac' was changed after takc wrote it" in r.stderr, "the edited file is named", r.stderr[:300])
        check(edited.read_bytes() == bytes(data), "the edited file is left alone")
        convert("the same with -overwrite", (4, 4, 0, 0), "-d", "-f=flac", "-overwrite", ed_src, ed_out)
        convert("and once more without", (4, 0, 4, 0), "-d", "-f=flac", ed_src, ed_out)

        # An edit far inside a long file. takc samples a source of this size in sixteen pieces of 64 KiB, which begin
        # every 160 KB: the edited bytes lie between the first two, where a sample would miss them.
        long_src, long_out = work / "edit_long", work / "edit_long_out"
        long_src.mkdir()
        write_wav_16s(tmp / "edit_long.wav", make_pcm16_stereo(44100, 9) * 14)
        for name in ("copied", "edited"):
            r = run("-e", "-x", "-p0", "-q", tmp / "edit_long.wav", long_src / f"{name}.takx")
            check(r.returncode == 0, f"made {name}.takx of 14 seconds")
        convert("two long files", (2, 2, 0, 0), "-d", long_src, long_out)
        edited, copied = long_out / "edited.wav", long_out / "copied.wav"
        data = bytearray(edited.read_bytes())
        check(len(data) > 2 << 20, "they are longer than 1 MiB")
        data[100000:100200] = bytes(200)
        edited.write_bytes(bytes(data))
        for path in (edited, copied):
            os.utime(path, (later, later))
        for label, expected, options in (
            ("200 bytes edited, same options", (2, 0, 1, 1), []),
            ("200 bytes edited, other options", (2, 1, 0, 1), ["--pcm-bits=24"]),
        ):
            r = convert(label, expected, "-d", *options, long_src, long_out)
            check("edited.wav' was changed after takc wrote it" in r.stderr, f"{label}: the edited file is named", r.stderr[:300])
            check(edited.read_bytes() == bytes(data), f"{label}: the edited file is left alone")
        check(len(read_wav_pcm(copied)) == 14 * 44100 * 6, "the copied file, which nobody edited, is converted again")

        print("\n=== 4. Both directions in one folder ===")
        one = work / "one_folder"
        shutil.copytree(ed_src, one)
        takx_before = {p.name: p.read_bytes() for p in one.glob("*.takx")}
        convert("decode beside the .takx files", (4, 4, 0, 0), "-d", one)
        convert("encode the results, whose outputs exist", (4, 0, 0, 4), "-e", "-x", one)
        # Once the folder has a record of its own .takx files, they are still not replaced by their copies.
        convert("the same with -overwrite", (4, 4, 0, 0), "-e", "-x", "-overwrite", one)
        convert("decode again", (4, 0, 0, 4), "-d", one)
        convert("decode again with -overwrite", (4, 4, 0, 0), "-d", "-overwrite", one)
        r = convert("encode again", (4, 0, 0, 4), "-e", "-x", one)
        check(r.stderr.count("already exists and is not tracked") == 4, "a pair of files has one direction in the record", r.stderr[:300])
        archive = work / "archive"
        archive_src = work / "archive_src"
        archive_src.mkdir()
        write_flac_with_blocks(archive_src / "a.flac", make_pcm16_stereo(4000, 5), [("TITLE", "Kept")], [], [])
        convert("a library from a .flac file", (1, 1, 0, 0), "-e", "-x", archive_src, archive)
        archived = (archive / "a.takx").read_bytes()
        convert("its .wav copy in the same folder", (1, 1, 0, 0), "-d", archive)
        r = convert("the copy does not replace its source", (1, 0, 0, 1), "-e", "-x", archive)
        check(
            "is the file that 'a.wav' was made from" in r.stderr and (archive / "a.takx").read_bytes() == archived,
            "the .takx file with the tags is left alone",
            r.stderr[:300],
        )
        check(len(takx_before) == 4, "four files were compared")

        print("\n=== 5. Samples that FLAC cannot hold, .tak files, correction files, damage ===")
        kinds = work / "kinds"
        kinds.mkdir()
        float_pcm = struct.pack("<6000f", *(0.6 * ((i * 37) % 200 - 100) / 100.0 for i in range(6000)))
        int32_pcm = struct.pack("<6000i", *(((i * 7919) % 100003 - 50000) * 20011 for i in range(6000)))
        int8_pcm = bytes((i * 31) % 256 for i in range(6000))
        sources = {"float": (float_pcm, 3, 32), "int32": (int32_pcm, 1, 32), "int8": (int8_pcm, 1, 8)}
        for name, (pcm, tag, bits) in sources.items():
            write_wav(tmp / f"{name}.wav", pcm, tag, 2, bits)
            check(run("-e", "-x", "-p1", "-q", tmp / f"{name}.wav", kinds / f"{name}.takx").returncode == 0, f"made {name}.takx")
        r = convert("8-bit, 32-bit and floating-point to .flac", (3, 2, 0, 1), "-d", "-f=flac", kinds, work / "kinds_flac")
        check("float.takx" in r.stderr and "--pcm-bits=24" in r.stderr, "the floating-point file is named, with a way out", r.stderr[:300])
        check(not (work / "kinds_flac" / "float.flac").exists(), "no .flac file with converted samples is written")
        convert("the same with --pcm-bits=24", (3, 3, 0, 0), "-d", "-f=flac", "--pcm-bits=24", kinds, work / "kinds_flac")
        convert("--pcm-bits=24 to .wav", (3, 3, 0, 0), "-d", "--pcm-bits=24", kinds, work / "kinds_wav24")
        check(len(read_wav_pcm(work / "kinds_wav24" / "float.wav")) == 6000 * 3, "--pcm-bits=24 writes 24-bit samples")
        convert("all of them to .wav", (3, 3, 0, 0), "-d", kinds, work / "kinds_wav")
        same = all((work / "kinds_wav" / f"{n}.wav").read_bytes() == (tmp / f"{n}.wav").read_bytes() for n in sources)
        check(same, ".wav files of every sample type are restored byte for byte")

        # What the encoders refuse, in every container with a built-in reader, longer and shorter than the 64 KiB
        # that a dry run reads.
        wide = work / "wide"
        wide.mkdir()
        for size, frames in (("short", 2000), ("long", 40000)):
            samples = [((i * 7919) % 100003 - 50000) for i in range(2 * frames)]
            for kind, code, tag, bits, scale in (("f32", "f", 3, 32, 2.0**-17), ("i32", "i", 1, 32, 20011), ("i16", "h", 1, 16, 0.5)):
                pcm = struct.pack(f"<{2 * frames}{code}", *(v * scale if code == "f" else int(v * scale) for v in samples))
                base = wide / f"{size}_{kind}.wav"
                write_wav(base, pcm, tag, 2, bits)
                made = run("-e", "-x", "-p0", "-q", "-overwrite", base, tmp / "wide.takx")
                exts = ["aiff", "caf", "au", "w64", "rf64"] + ["flac"] * (kind != "f32") + ["qoa"] * (kind == "i16")
                for ext in exts:
                    if made.returncode == 0:
                        made = run("-d", "-q", f"-f={ext}", tmp / "wide.takx", wide / f"{size}_{kind}_{ext}.{ext}")
                if made.returncode != 0:
                    raise AssertionError(f"cannot make the sources: {made.stderr}")
        many = len(list(wide.iterdir()))
        good = len([p for p in wide.iterdir() if "_i16" in p.name])
        check(many == 2 * (6 + 7 + 8) and good == 2 * 8, f"made {many} files, {good} of them with 16 bits")
        convert("all kinds to .takx", (many, many, 0, 0), "-e", "-x", "-p0", wide, work / "wide_takx")
        r = convert("all kinds to .tak", (many, good, 0, many - good), "-e", "-tak", "-p0", wide, work / "wide_tak")
        check("--pcm-bits=24" in r.stderr, "the message names a way out", r.stderr[:300])
        convert("all kinds to .tak with --pcm-bits=24", (many, many, 0, 0), "-e", "-tak", "-p0", "--pcm-bits=24", wide, work / "wide_tak24")
        convert("all kinds to lossy .tak", (many, many - 14, 0, 14), "-e", "-tak", "-lossy", wide, work / "wide_lossy")

        odd = work / "odd"
        odd.mkdir()
        write_wav(odd / "channels.wav", bytes(2 * 8 * 3000), 1, 8, 16)
        write_wav(odd / "rate.wav", bytes(4 * 3000), 1, 2, 16, rate=4000)
        write_wav(odd / "empty.wav", b"", 1, 2, 16)
        write_wav(odd / "half_sample.wav", b"\1\2", 1, 2, 16)
        write_wav(odd / "cut.wav", bytes(4 * 30000), 1, 2, 16)
        (odd / "cut.wav").write_bytes((odd / "cut.wav").read_bytes()[:50000])
        (odd / "noise.wav").write_bytes(b"no audio at all " * 40)
        (odd / "noise.flac").write_bytes(b"no audio at all " * 40)
        (odd / "noise.mp3").write_bytes(b"no audio at all " * 40)
        (odd / "noise.tak").write_bytes(b"no audio at all " * 40)
        (odd / "nothing.aiff").write_bytes(b"")
        shutil.move(odd / "noise.flac", odd / "noise_flac.flac")
        shutil.move(odd / "noise.mp3", odd / "noise_mp3.mp3")
        shutil.move(odd / "noise.tak", odd / "noise_tak.tak")
        convert("odd and damaged files to .takx", (10, 3, 0, 7), "-e", "-x", "-p0", odd, work / "odd_takx")
        convert("odd and damaged files to .tak", (9, 0, 0, 9), "-e", "-tak", "-p0", odd, work / "odd_tak")
        convert("a damaged .tak file back", (1, 0, 0, 1), "-d", odd, work / "odd_back")

        strict = work / "strict"
        strict.mkdir()
        plain_pcm = struct.pack("<6000h", *((i * 7919) % 20011 - 10000 for i in range(6000)))
        for name, extra in (("plain", 0), ("extra2", 2 << 20), ("extra17", 17 << 20)):
            write_wav(strict / f"{name}.wav", plain_pcm, 1, 2, 16)
            if extra:  # a chunk after the audio
                data = bytearray((strict / f"{name}.wav").read_bytes())
                data += b"note" + struct.pack("<I", extra) + bytes(range(256)) * (extra // 256)
                data[4:8] = struct.pack("<I", len(data) - 8)
                (strict / f"{name}.wav").write_bytes(data)
        shutil.copyfile(tmp / "float.wav", strict / "float.wav")
        shutil.copyfile(wide / "short_i16_flac.flac", strict / "other.flac")
        for flag, ext in (("-x", "takx"), ("-tak", "tak")):
            r = run("-e", flag, "-p0", "-q", strict / "plain.wav", strict / f"from_{ext}.{ext}")
            check(r.returncode == 0, f"made a .{ext} file", r.stderr[:300])
        r = convert("the same files to .tak without it", (6, 5, 0, 1), "-e", "-tak", "-p0", strict, work / "strict_not")
        warned = [ln for ln in r.stderr.splitlines() if ln.startswith("Warning")]
        check(
            len(warned) == 2 and "extra17.wav" in warned[0] and "extra2.wav" in warned[1],
            "a warning names the files with more than 1 MiB of other chunks",
            r.stderr[:600],
        )
        for name, rc in (("extra17", 1), ("extra2", 1), ("plain", 0)):
            out = tmp / f"strict_{name}.tak"
            r = run("-e", "-tak", "-p0", "-q", "--strict-archival", strict / f"{name}.wav", out)
            check(r.returncode == rc and out.exists() == (rc == 0), f"--strict-archival, {name}.wav alone", r.stderr[:300])
            r = run("-e", "-tak", "-p0", "-q", "-overwrite", strict / f"{name}.wav", out)
            check(r.returncode == 0 and ("Warning" in r.stderr) == (rc == 1), f"without it, {name}.wav alone", r.stderr[:300])
        archive = ("-p0", "--strict-archival")
        convert("--strict-archival to .takx", (6, 5, 0, 1), "-e", "-x", *archive, strict, work / "strict_takx")
        convert("--strict-archival to .tak", (6, 2, 0, 4), "-e", "-tak", *archive, strict, work / "strict_tak")
        for i, option in enumerate(("-lossy", "-wm0", "-ihs", "--pcm-bits=24")):
            for flag in ("-x", "-tak"):
                convert(f"--strict-archival {flag} {option}", (6, 0, 0, 6), "-e", flag, *archive, option, strict, work / f"strict{flag}{i}")
        for kind, names in (("takx", ("plain", "extra2", "extra17", "float")), ("tak", ("plain",))):
            r = run("-d", "-q", work / f"strict_{kind}", work / f"strict_{kind}_back")
            same = [(work / f"strict_{kind}_back" / f"{n}.wav").read_bytes() == (strict / f"{n}.wav").read_bytes() for n in names]
            check(r.returncode == 0 and all(same), f"--strict-archival: .{kind} files restore the whole .wav file", str(same))

        tak_lib = work / "tak_library"
        flac_src = work / "flac_src"
        flac_src.mkdir()
        flac_stems = [s for s, m in meta_of.items() if m[0]][:3]
        for i, stem in enumerate(flac_stems):
            shutil.copyfile(music / f"{stem}.flac", flac_src / f"{i}.flac")
        convert(".flac -> .tak", (3, 3, 0, 0), "-e", "-tak", flac_src, tak_lib)
        convert(".tak -> .flac", (3, 3, 0, 0), "-d", "-f=flac", tak_lib, work / "tak_back")
        ok = True
        for i, stem in enumerate(flac_stems):
            back = work / "tak_back" / f"{i}.flac"
            got_tags, got_cues, got_pics = extract_flac_blocks(back)
            tags, cues, pics = meta_of[stem]
            ok = ok and flac_audio_md5(back) == hashlib.md5(pcm_of[stem]).digest()
            ok = ok and sorted((k.upper(), v) for k, v in got_tags) == sorted(tags) and got_cues == cues and got_pics == pics
        check(ok, "audio, tags, cue sheets and pictures also survive .tak")

        hybrid = work / "hybrid"
        hybrid.mkdir()
        noise = random.Random(77)
        hyb_pcm = struct.pack("<40000h", *(noise.randint(-12000, 12000) for _ in range(40000)))
        write_wav_16s(tmp / "hybrid.wav", hyb_pcm)
        check(run("-e", "-x", "-lossy0", "-c", "-q", tmp / "hybrid.wav", hybrid / "h.takx").returncode == 0, "made a hybrid pair")
        hyb_out = work / "hybrid_out"
        convert("a lossy file with its correction file", (1, 1, 0, 0), "-d", "-f=flac", hybrid, hyb_out)
        check(flac_audio_md5(hyb_out / "h.flac") == hashlib.md5(hyb_pcm).digest(), "it is restored losslessly")
        convert("-c with the correction file", (1, 1, 0, 0), "-d", "-f=flac", "-c", hybrid, hyb_out)
        (hybrid / "h.takxc").unlink()
        r = convert("-c without it", (1, 0, 0, 1), "-d", "-f=flac", "-c", hybrid, work / "hybrid_required")
        check("h.takxc" in r.stderr, "the missing correction file is named", r.stderr[:300])
        convert("the correction file is gone", (1, 1, 0, 0), "-d", "-f=flac", hybrid, hyb_out)
        check(flac_audio_md5(hyb_out / "h.flac") != hashlib.md5(hyb_pcm).digest(), "it is converted again, now lossy")

        damaged = work / "damaged"
        shutil.copytree(ed_src, damaged)
        cut = (damaged / "song0.takx").read_bytes()
        (damaged / "song0.takx").write_bytes(cut[:20])
        r = convert("a cut-off header", (4, 3, 0, 1), "-d", "-f=flac", damaged, work / "damaged_out")
        check("song0.takx" in r.stderr and not (work / "damaged_out" / "song0.flac").exists(), "it is named and leaves no output")
        spoiled = bytearray(cut)
        spoiled[len(spoiled) // 2] ^= 0x55
        (damaged / "song0.takx").write_bytes(bytes(spoiled))
        for fmt in ("flac", "wav"):
            r = run("-d", f"-f={fmt}", damaged, work / f"damaged_{fmt}")
            check(
                r.returncode == 1
                and parse_summary(r.stdout)[:4] == (4, 3, 0, 1)
                and failed_names(r.stderr) == ["song0.takx"]
                and sorted(p.name for p in (work / f"damaged_{fmt}").iterdir())
                == [".takc_state.tsv", *(f"song{i}.{fmt}" for i in (1, 2, 3))],
                f"damaged audio: no .{fmt} file, the others are converted",
                f"rc={r.returncode}, stderr={r.stderr.strip()[:300]!r}",
            )

        print("\n=== 6. Refused options ===")
        nowhere = work / "nowhere"
        single = ed_src / "song0.takx"
        before = snapshot(work)
        for args, word in (
            (["-d", "-f=mp3", ed_src, nowhere], ".wav or .flac"),
            (["-d", "-x", ed_src, nowhere], "-tak and -x"),
            (["-d", "-f=flac", "--backend=ffmpeg", ed_src, nowhere], "--backend=ffmpeg"),
            (["-d", "-oc=alaw", ed_src, nowhere], "--out-codec"),
            (["-d", "--recover", ed_src, nowhere], "--recover"),
            (["-d", "--seek=0:100", ed_src, nowhere], "--seek"),
            (["-d", ed_src, "-"], "stdout"),
            (["-d", music, nowhere], "no .takx or .tak file"),
            (["-e", "-f=flac", music, nowhere], "-d to convert back"),
            (["--verify", "--dry-run", ed_src], "--dry-run"),
            (["-d", "--dry-run", single, nowhere], "--dry-run"),
            (["-e", "--dry-run", music / "missing", nowhere], "--dry-run"),
        ):
            r = run(*args)
            shown = " ".join(str(a) for a in args if isinstance(a, str))
            check(r.returncode == 1 and word in r.stderr, f"{shown} is refused", f"rc={r.returncode}, stderr={r.stderr[:200]!r}")
        check(snapshot(work) == before, "none of them wrote anything")

        print("\n=== 7. Interrupted run ===")
        long_src = work / "long"
        long_src.mkdir()
        long_pcm = make_pcm16_stereo(44100, 3) * 20
        write_wav_16s(tmp / "long.wav", long_pcm)
        check(run("-e", "-x", "-p0", "-q", tmp / "long.wav", long_src / "00.takx").returncode == 0, "made a long file")
        for i in range(1, 16):
            shutil.copyfile(long_src / "00.takx", long_src / f"{i:02d}.takx")
        long_out = work / "long_out"
        flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
        proc = subprocess.Popen(
            [takc, "-d", "-f=flac", "-tn2", str(long_src), str(long_out)],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            env=env,
            creationflags=flags,
        )
        deadline = time.time() + 60
        while time.time() < deadline and proc.poll() is None and not list(long_out.glob("*.flac")):
            time.sleep(0.01)
        alive = proc.poll() is None
        if alive:
            proc.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGTERM)
        rc = proc.wait(timeout=60)
        done = sorted(p.name for p in long_out.glob("*.flac"))
        check(alive and rc == 1 and 1 <= len(done) < 16, "the run stops early and exits 1", f"alive={alive}, rc={rc}, files={len(done)}")
        others = sorted(p.name for p in long_out.iterdir() if p.suffix != ".flac")
        check(others == [".takc_state.tsv"], "it leaves no temporary file", str(others))
        want = hashlib.md5(long_pcm).digest()
        check(all(flac_audio_md5(long_out / n) == want for n in done), "every file it wrote is complete")
        r = run("-e", "-x", "-p0", "-q", long_out, work / "long_check")
        check(r.returncode == 0 and parse_summary(r.stdout)[1] == len(done), "and decodes", r.stderr[:200])
        convert("the next run does the rest", (16, 16 - len(done), len(done), 0), "-d", "-f=flac", long_src, long_out)

        slow_src = work / "slow"
        slow_src.mkdir()
        write_wav_16s(tmp / "slow.wav", long_pcm * 3)
        check(run("-e", "-x", "-p0", "-q", tmp / "slow.wav", slow_src / "0.takx").returncode == 0, "made a longer file")
        shutil.copyfile(slow_src / "0.takx", slow_src / "1.takx")
        for threads in (1, 2):
            args = [takc, "-d", "-f=flac", f"-tn{threads}", str(slow_src)]
            began = time.perf_counter()
            subprocess.run([*args, str(work / f"slow_all{threads}")], stdin=subprocess.DEVNULL, capture_output=True, env=env, check=True)
            whole_run = time.perf_counter() - began
            out = work / f"slow_out{threads}"
            proc = subprocess.Popen(
                [*args, str(out)],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
                text=True,
                encoding="utf-8",
                env=env,
                creationflags=flags,
            )
            deadline = time.time() + 60
            while time.time() < deadline and proc.poll() is None and not (out.is_dir() and any(out.iterdir())):
                time.sleep(0.01)
            proc.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGTERM)
            began = time.perf_counter()
            stderr = proc.communicate(timeout=60)[1]
            stopped = time.perf_counter() - began
            check(
                proc.returncode == 1 and stopped < whole_run / 3 and stderr.count("\n") == 1 and not list(out.glob("*.flac")),
                f"-tn{threads}: the run stops within a file, and that is no failure",
                f"rc={proc.returncode}, stopped after {stopped:.2f} s of {whole_run:.2f} s, stderr={stderr[:300]!r}",
            )

        # To .wav there is only the decoding, which is the first step to .flac too. Its temporary file shows how far it got.
        (work / "slow_tak").mkdir()
        r = run("-e", "-tak", "-p0", "-q", tmp / "slow.wav", work / "slow_tak" / "0.tak")
        check(r.returncode == 0, "made a longer .tak file", r.stderr[:200])
        full = (tmp / "slow.wav").stat().st_size
        for src in (slow_src, work / "slow_tak"):
            reached = []
            clean = True
            for attempt in range(3):  # a busy machine may send the signal late
                out = work / f"{src.name}_wav{attempt}"
                proc = subprocess.Popen(
                    [takc, "-d", "-f=wav", "-tn1", str(src), str(out)],
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.PIPE,
                    text=True,
                    encoding="utf-8",
                    env=env,
                    creationflags=flags,
                )
                size = -1
                while proc.poll() is None:
                    waiting = size < 0
                    for f in out.glob("*"):
                        with contextlib.suppress(OSError):
                            size = max(size, f.stat().st_size)
                    if waiting and size >= 0:
                        proc.send_signal(signal.CTRL_BREAK_EVENT if os.name == "nt" else signal.SIGTERM)
                    time.sleep(0.002)
                stderr = proc.communicate(timeout=60)[1]
                reached.append(size / full)
                clean = clean and proc.returncode == 1 and stderr.count("\n") == 1 and not list(out.glob("*.wav"))
            check(
                clean and min(reached) < 0.5,
                f"{src.name}: the run stops within the decoding of a file, and that is no failure",
                f"rc={proc.returncode}, reached {reached}, stderr={stderr[:300]!r}",
            )

        print("\n=== 8. Data after the end of a .takx stream ===")
        tails = work / "tails"
        tails.mkdir()
        pcm_a, pcm_b = make_pcm16_stereo(44100, 5), make_pcm16_stereo(22050, 6)
        for name, pcm in (("a", pcm_a), ("b", pcm_b)):
            write_wav_16s(tmp / f"{name}.wav", pcm)
            check(run("-e", "-x", "-p0", "-q", tmp / f"{name}.wav", tmp / f"{name}.takx").returncode == 0, f"made {name}.takx")
        raw_a, raw_b = (tmp / "a.takx").read_bytes(), (tmp / "b.takx").read_bytes()
        cases = {"plain": b"", "joined": raw_b, "longer": raw_a + raw_b, "junk": b"some junk", "id3v1": b"TAG" + bytes(125)}
        for name, tail in cases.items():
            (tails / f"{name}.takx").write_bytes(raw_a + tail)
        frames = len(pcm_a) // 4

        def warned(r: subprocess.CompletedProcess[str], name: str) -> bool:
            size = len(cases[name])
            return (f"{size} byte(s) after the end" in r.stderr) if size else "after the end" not in r.stderr

        for name in cases:
            src = tails / f"{name}.takx"
            r = run("-fi", src)
            check(
                r.returncode == 0 and re.search(rf"^Samples: +{frames} ", r.stdout, re.M) is not None and warned(r, name),
                f"{name}: -fi shows the length of the first stream",
                f"rc={r.returncode}, stderr={r.stderr[:200]!r}",
            )
            r = run("-t", src)
            check(r.returncode == 0 and warned(r, name), f"{name}: -t", f"rc={r.returncode}, stderr={r.stderr[:200]!r}")
            for args, want in (([], pcm_a), (["--seek=40000:"], pcm_a[160000:]), (["--seek=100:300"], pcm_a[400:1200])):
                out = tmp / f"tail_{name}.flac"
                r = run("-d", "-f=flac", "-overwrite", *args, src, out)
                check(
                    r.returncode == 0 and warned(r, name) and flac_audio_md5(out) == hashlib.md5(want).digest(),
                    f"{name}: {' '.join(args) or 'the whole file'} to .flac",
                    f"rc={r.returncode}, stderr={r.stderr[:200]!r}",
                )
            with src.open("rb") as f:
                p = subprocess.run([takc, "-d", "-", "-"], stdin=f, capture_output=True, env=env)
            r = subprocess.CompletedProcess(p.args, p.returncode, "", p.stderr.decode("utf-8", "replace"))
            check(p.returncode == 0 and warned(r, name) and p.stdout.endswith(pcm_a), f"{name}: through a pipe", r.stderr[:200])

        def warnings_per_file(r: subprocess.CompletedProcess[str]) -> bool:
            lines = [line for line in r.stderr.splitlines() if "after the end" in line]
            return len(lines) == 4 and all(
                any(f"{len(tail)} byte(s)" in line and f"{name}.takx" in line for line in lines)
                for name, tail in cases.items()
                if tail
            )

        check(warnings_per_file(convert("to .flac", (5, 5, 0, 0), "-d", "-f=flac", tails, work / "tails_flac")), "one warning for each")
        check(warnings_per_file(convert("to .tak", (5, 5, 0, 0), "-e", "-tak", tails, work / "tails_tak")), "one warning for each")
        for name in cases:
            check(flac_audio_md5(work / "tails_flac" / f"{name}.flac") == hashlib.md5(pcm_a).digest(), f"{name}: audio of the first stream")
        r = run("--verify", tails)
        check(r.returncode == 0 and warnings_per_file(r), "--verify passes with one warning for each", r.stderr[:300])
        joined = tails / "joined.takx"
        for args in (["-e", "-tak"], ["-d", "-f=wav"], ["-d", "-f=wav", "--recover"]):
            r = run(*args, "-overwrite", joined, joined)
            check(
                r.returncode == 1 and f"{len(raw_b)} byte(s)" in r.stderr and joined.read_bytes() == raw_a + raw_b,
                f"{' '.join(args)} does not replace a file when data would be lost",
                r.stderr[:200],
            )

        # The tag block at the end of a .tak file belongs to the file.
        tagged = tmp / "tagged.tak"
        r = run("-e", "-tak", "-tt", "TITLE=Kept", "-q", tmp / "a.wav", tagged)
        check(r.returncode == 0 and b"APETAGEX" in tagged.read_bytes()[-32:], "made a .tak file with a tag block", r.stderr[:200])
        r = run("-d", "-f=flac", "-overwrite", tagged, tmp / "tagged.flac")
        check(
            r.returncode == 0 and "after the end" not in r.stderr and ("TITLE", "Kept") in extract_flac_blocks(tmp / "tagged.flac")[0],
            "it is read without a warning, and its tags are kept",
            r.stderr[:200],
        )

        suffix = ".exe" if os.name == "nt" else ""
        folder = Path(takc).parent
        tag_tool = next((p for p in (folder / f"takx_tag{suffix}", folder / "bin" / f"takx_tag{suffix}") if p.is_file()), None)
        print(f"takx_tag: {tag_tool or 'not found next to takc, not tested here'}")
        for name, tail in cases.items() if tag_tool else ():
            src = tails / f"{name}.takx"
            r = subprocess.run([str(tag_tool), "--set", "TITLE=New", str(src)], capture_output=True, text=True, errors="replace")
            if tail:
                check(r.returncode == 1 and f"{len(tail)} byte(s)" in r.stderr, f"{name}: takx_tag refuses to change it", r.stderr[:200])
            else:
                check(r.returncode == 0, f"{name}: takx_tag changes it", r.stderr[:200])
                src.write_bytes(raw_a)
        check(
            all((tails / f"{name}.takx").read_bytes() == raw_a + tail for name, tail in cases.items())
            and len(list(tails.iterdir())) == len(cases),
            "every source file is as it was",
        )
        print("\n=== 9. Several files at once give what one after another gives ===")
        many_src = work / "many"
        many_src.mkdir()
        for i in range(24):
            shutil.copyfile(next(library.rglob(f"*{i:03d}.takx")), many_src / f"{i:02d}.takx")
        shutil.copyfile(long_src / "00.takx", many_src / "03.takx")  # its successors are ready before it
        for bad in (many_src / "05.takx", many_src / "17.takx"):
            data = bytearray(bad.read_bytes())
            data[len(data) // 2] ^= 0x55
            bad.write_bytes(bytes(data))
        with (many_src / "13.takx").open("ab") as f:
            f.write(b"some junk")
        shutil.copyfile(kinds / "float.takx", many_src / "08.takx")
        shutil.copyfile(many_src / "11.takx", many_src / "11.tak")  # two sources for one output
        shutil.copyfile(tak_lib / "0.tak", many_src / "20a.tak")
        whole = (tak_lib / "0.tak").read_bytes()
        (many_src / "20b.tak").write_bytes(whole[: whole.index(b"APETAGEX") - 100])  # the tags follow the audio
        results = {}
        for threads in (1, 2, 4, 9):
            out = work / f"many_out{threads}"
            out.mkdir()
            (out / "14.flac").write_bytes(b"not written by takc")
            r = run("-d", "-f=flac", f"-tn{threads}", many_src, out)
            check(
                r.returncode == 1
                and parse_summary(r.stdout)[:4] == (27, 20, 0, 7)
                and failed_names(r.stderr) == ["05.takx", "08.takx", "11.tak", "11.takx", "14.takx", "17.takx", "20b.tak"],
                f"-tn{threads}: 20 converted, 7 failed",
                f"rc={r.returncode}, {r.stdout.strip()[:200]!r}, stderr={r.stderr.strip()[:900]!r}",
            )
            lines = [ln for ln in r.stderr.splitlines() if ".takx" in ln]
            at = [i for i, ln in enumerate(lines) if "9 byte(s) after the end" in ln and "13.takx" in ln]
            check(len(at) == 1 and "11.takx" in lines[at[0] - 1] and "14.takx" in lines[at[0] + 1], f"-tn{threads}: the warning is in its place", str(lines)[:600])
            files = {p.name: sha(p.read_bytes()) for p in out.iterdir() if p.suffix == ".flac"}
            state = sorted(ln.split("\t")[0] for ln in (out / ".takc_state.tsv").read_text(encoding="utf-8").splitlines()[1:])
            results[threads] = (r.returncode, files, state, (r.stdout + r.stderr).replace(out.name, "out"))
        check(len(results[1][1]) == 21, "20 files and the one that was there", str(sorted(results[1][1])))
        for threads in (2, 4, 9):
            for what, one, several in zip(("exit code", "files", "record", "messages"), results[1], results[threads]):
                check(one == several, f"-tn{threads}: the same {what} as with -tn1", f"{one!r}\n{several!r}"[:900])

        print("\n=== 10. A .tak file that ends within its tag block ===")
        cuts = work / "cuts"
        cuts.mkdir()
        write_wav_16s(tmp / "cut.wav", make_pcm16_stereo(3000, 5))
        for name, args in (("tagged", ["-tt", "TITLE=Kept"]), ("bare", [])):
            r = run("-e", "-tak", "-p0", *args, "-q", tmp / "cut.wav", cuts / f"{name}.tak")
            check(r.returncode == 0, f"made {name}.tak", r.stderr[:200])
        whole = (cuts / "tagged.tak").read_bytes()
        audio_end = whole.index(b"APETAGEX")
        check(len(whole) - audio_end > 64 and whole[:audio_end] == (cuts / "bare.tak").read_bytes(), "the tag block follows the audio")
        for end in range(audio_end + 1, len(whole)):
            (cuts / f"cut{end - audio_end:03d}.tak").write_bytes(whole[:end])
        cut_names = {p.name for p in cuts.glob("cut*.tak")}
        # Not cut off: an ID3v1 tag behind the block, the footer of an empty tag without a header, and other data.
        (cuts / "id3v1.tak").write_bytes(whole + b"TAG" + bytes(125))
        (cuts / "empty.tak").write_bytes(whole[:audio_end] + struct.pack("<8s4I8x", b"APETAGEX", 2000, 32, 0, 0))
        (cuts / "other.tak").write_bytes(whole[:audio_end] + b"some junk")
        sources = len(list(cuts.iterdir()))

        def warned_files(stderr: str) -> list[str]:
            return sorted(m[1] for line in stderr.splitlines() if (m := re.fullmatch(r"Warning: .*tag block.*\((?:.*[/\\])?([^/\\]+\.tak)\)\.", line)))

        r = run("--verify", cuts)
        check(
            r.returncode == 0 and len(cut_names) == len(whole) - audio_end - 1 and warned_files(r.stderr) == sorted(cut_names),
            f"--verify: one warning for each of {len(cut_names)} cuts and none for a whole block",
            f"rc={r.returncode}, stderr={r.stderr[:300]!r}",
        )
        for way, args in (("to .flac", ["-d", "-f=flac"]), ("to .wav", ["-d"]), ("to .takx", ["-e", "-x", "-p0"])):
            r = convert(way, (sources, sources, 0, 0), *args, cuts, work / f"cuts {way[3:]}")
            check(warned_files(r.stderr) == sorted(cut_names), f"{way}: one warning for each cut", r.stderr[:300])
        wrong = []
        for src in sorted(cuts.iterdir()):
            want = [src.name] if src.name in cut_names else []
            for args in (["-t", src], ["-d", "-overwrite", src, tmp / "cut_out.wav"]):
                r = run("-q", *args)
                if r.returncode != 0 or warned_files(r.stderr) != want or r.stderr.count("\n") != len(want):
                    wrong.append(f"{args[0]} {src.name}: rc={r.returncode}, {r.stderr!r}")
        check(not wrong, f"-t and -d: the same for each of {sources} files", str(wrong[:3]))
        for args in (["-d", "-f=flac"], ["-d", "-f=flac", "--seek=100:200"], ["-e", "-x"], ["--verify"]):
            for name, want in (("cut040.tak", ["cut040.tak"]), ("tagged.tak", [])):
                out = [] if args == ["--verify"] else ["-overwrite", cuts / name, tmp / ("cut_out" + (".takx" if "-x" in args else ".flac"))]
                r = run(*args, "-q", *(out or [cuts / name]))
                check(r.returncode == 0 and warned_files(r.stderr) == want, f"{' '.join(args)} {name}", f"rc={r.returncode}, stderr={r.stderr[:300]!r}")

        # A stream from a pipe does not say where its last frame is, and --seek does not decode up to there.
        rng = random.Random(15)
        pictures = [build_picture_block(3, "image/png", "", 2, 2, 24, 0, rng.randbytes(600_000))]
        write_flac_with_blocks(tmp / "piped.flac", rng.randbytes(4 * 120_000), [("TITLE", "Kept")], [], pictures)
        piped = subprocess.run([takc, "-e", "-tak", "-p0", "-q", str(tmp / "piped.flac"), "-"], stdin=subprocess.DEVNULL, capture_output=True, env=env).stdout
        audio_end = piped.rindex(b"APETAGEX", 0, len(piped) - 32)
        check(audio_end > 256 * 1024 and len(piped) - audio_end > 600_000, "made a .tak stream with 11 frames and a long tag block", f"{audio_end}, {len(piped)}")
        ends = {"whole": len(piped), "no_tags": audio_end, "cut_1": audio_end + 1, "cut_40": audio_end + 40, "cut_picture": audio_end + 300_000, "cut_last": len(piped) - 33}
        wrong = []
        for name, end in ends.items():
            src = tmp / f"piped_{name}.tak"
            src.write_bytes(piped[:end])
            for args in (["-t"], ["-t", "--seek=100:200"], ["-t", "--seek=60000:60100"], ["-t", "--seek=119900"], ["-d", "-f=flac", "--seek=100:200"]):
                r = run(*args, "-q", "-overwrite", src, *([tmp / "piped_out.flac"] if "-d" in args else []))
                if r.returncode != 0 or warned_files(r.stderr) != ([src.name] if name.startswith("cut") else []):
                    wrong.append(f"{' '.join(args)} {src.name}: rc={r.returncode}, {r.stderr[:200]!r}")
        check(not wrong, f"a stream from a pipe, whole or cut off, with and without --seek ({len(ends)} files, 5 ways)", str(wrong[:12]))
        broken = bytearray(piped[: audio_end + 40])
        broken[audio_end - 5000] ^= 0xFF
        (tmp / "piped_broken.tak").write_bytes(broken)
        r = run("-t", "--seek=100:200", "-q", tmp / "piped_broken.tak")
        check(r.returncode == 0 and r.stderr == "", "--seek says nothing about tags behind a damaged last frame", f"rc={r.returncode}, stderr={r.stderr[:300]!r}")

        leftovers = [p.name for p in scratch.iterdir()]
        check(not leftovers, "no temporary file is left behind", str(leftovers[:5]))

    print(f"\nSummary: {counts['passed']} passed, {counts['failed']} failed")
    return 0 if counts["failed"] == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
