#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""End-to-end tests of `takc --verify --source <music> --record <library>` against the rules in README.md:
which originals of a library that takc 2.14.0 or older converted are recorded, which are named, and that nothing else
is changed.

Libraries are converted with the takc under test and then lose the lines that takc 2.14.0 did not write. With
`--old-takc <path>` a real takc 2.14.0 converts the library of 200 files.
Needs only the Python standard library (and ffmpeg on PATH for the FFmpeg checks).
"""
from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

from test_flac_cuesheet import write_flac_with_blocks
from test_folder_convert import (
    make_pcm16_stereo,
    parse_summary,
    resolve_takc,
    write_aiff_16s,
    write_au_16s,
    write_caf_16s,
    write_wav_16s,
)
from test_folder_source import (
    FOLDERS,
    FRAMES,
    RECORD,
    decode_to_pcm_md5,
    find_flac_audio_offset,
    find_takx_audio_offset,
    flip_byte_in_file,
    norm_rel,
    parse_verify_source_output,
    run_shell_command,
    write_wav_24s,
)

WRITERS = [
    (".wav", write_wav_16s),
    (".aiff", write_aiff_16s),
    (".caf", write_caf_16s),
    (".au", write_au_16s),
    (".flac", lambda path, pcm: write_flac_with_blocks(path, pcm, [("TITLE", path.stem)], [], [])),
]


def content_lines(record: Path) -> dict[str, str]:
    """The lines that takc 2.15.0 and later add, by the name of the output. The last one of a name counts."""
    lines = record.read_text(encoding="utf-8").splitlines()
    return {bytes.fromhex(ln.split("\t")[0]).decode("utf-8"): ln for ln in lines if ln.count("\t") == 11}


def make_record_old(record: Path) -> None:
    lines = record.read_bytes().splitlines(keepends=True)
    record.write_bytes(b"".join(ln for ln in lines if ln.count(b"\t") != 11))


def snapshot(*roots: Path) -> dict[str, tuple[int, bytes]]:
    return {
        str(p): (p.stat().st_mtime_ns, p.read_bytes())
        for root in roots
        for p in root.rglob("*")
        if p.is_file() and p.name != RECORD
    }


def reports(stdout: str, word: str) -> dict[str, str]:
    """The files that the lines beginning with `word` name, each with its reason."""
    out = {}
    for ln in stdout.splitlines():
        if ln.startswith(word + ": "):
            name, _, why = ln[len(word) + 2 :].partition(" (")
            out[norm_rel(name)] = why.removesuffix(")")
    return out


def main() -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")

    parser = argparse.ArgumentParser()
    parser.add_argument("--takc", default=None)
    parser.add_argument("--old-takc", default=None, help="a takc 2.14.0 that converts the library of 200 files")
    parser.add_argument("--require-ffmpeg", action="store_true")
    args = parser.parse_args()

    takc = os.path.abspath(resolve_takc(args.takc))
    old_takc = os.path.abspath(args.old_takc) if args.old_takc else takc
    for binary in (takc, old_takc):
        if not os.path.exists(binary):
            print(f"[FAIL] takc binary not found: {binary}")
            return 1
    ffmpeg = shutil.which("ffmpeg")
    if args.require_ffmpeg and ffmpeg is None:
        print("[FAIL] --require-ffmpeg set, but ffmpeg is not on PATH")
        return 1

    counts = {"passed": 0, "failed": 0}

    def check(cond: bool, label: str, detail: str = "") -> None:
        counts["passed" if cond else "failed"] += 1
        print(f"  [{'PASS' if cond else 'FAIL'}] {label}" + (f" ({detail})" if detail and not cond else ""))

    def run(*cli_args: object, stop: str = "", path: str | None = None, binary: str = takc) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ)
        if stop:
            env["TAKC_TEST_STOP"] = stop
        if path is not None:
            env["PATH"] = path
        return subprocess.run(
            [binary, *map(str, cli_args)],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            env=env,
        )

    def record(src: Path, lib: Path, **how: str) -> subprocess.CompletedProcess[str]:
        return run("--verify", "--source", src, "--record", lib, **how)

    with tempfile.TemporaryDirectory(prefix="takx_record_") as td:
        work = Path(td)
        tmp_chk = work / "tmp_chk"
        tmp_chk.mkdir()

        # =====================================================================
        print("=== 1. 200 files of an old library, some damaged or changed ===")
        # =====================================================================
        src = work / "Music"
        lib = work / "Library"
        pcm: dict[str, bytes] = {}
        rels: list[str] = []
        for i in range(200):
            ext, write = WRITERS[i % 5]
            rel = f"{FOLDERS[i % 7 % 5]}/Track_{i:03d}{ext}"
            (src / rel).parent.mkdir(parents=True, exist_ok=True)
            pcm[rel] = make_pcm16_stereo(FRAMES, 3000 + i)
            write(src / rel, pcm[rel])
            rels.append(rel)
        r = run("-e", "-x", "-p0", "-q", src, lib, binary=old_takc)
        assert r.returncode == 0, r.stderr
        written = content_lines(lib / RECORD)
        assert len(written) == (0 if args.old_takc else 200), len(written)
        make_record_old(lib / RECORD)
        old_record = (lib / RECORD).read_bytes()

        def copy_of(rel: str) -> Path:
            return lib / Path(rel).with_suffix(".takx")

        want_differs: dict[str, str] = {}
        want_damaged: dict[str, str] = {}
        want_not: dict[str, str] = {}
        for i in range(4):  # .wav, .aiff, .caf, .au: other samples, and nothing in the file tells
            flip_byte_in_file(src / rels[i], (src / rels[i]).stat().st_size - 10, keep_mtime=True)
            want_differs[rels[i]] = "other samples"
        rate = src / rels[5]
        times = rate.stat()
        data = bytearray(rate.read_bytes())
        data[24:28] = (48000).to_bytes(4, "little")
        rate.write_bytes(data)
        os.utime(rate, ns=(times.st_atime_ns, times.st_mtime_ns))
        want_differs[rels[5]] = "16-bit 48000 Hz 2 ch, and the copy 16-bit 44100 Hz 2 ch"
        for i in (4, 9, 34):
            flac = src / rels[i]
            flip_byte_in_file(flac, find_flac_audio_offset(flac.read_bytes()), keep_mtime=True)
            want_damaged[rels[i]] = "copy still holds the audio"
        write_flac_with_blocks(src / rels[14], pcm[rels[14]], [("TITLE", "A new and longer title")], [], [])
        os.utime(src / rels[10], ns=(times.st_atime_ns, times.st_mtime_ns + 7_000_000_000))
        want_not[rels[14]] = want_not[rels[10]] = "is not the recorded one"
        (src / rels[15]).unlink()
        write_wav_16s(src / "Stranger.wav", make_pcm16_stereo(FRAMES, 1))
        copy_of(rels[20]).unlink()
        want_not[rels[20]] = "its copy is missing"
        with copy_of(rels[25]).open("ab") as f:
            f.write(b"\0")
        want_not[rels[25]] = "its copy was changed"
        for i in (30, 31, 34):
            takx = copy_of(rels[i])
            flip_byte_in_file(takx, find_takx_audio_offset(takx.read_bytes()), keep_mtime=True)
        want_differs[rels[30]] = want_differs[rels[31]] = "the copy is damaged"
        want_damaged[rels[34]] = "the copy is damaged too"
        same = set(rels) - set(want_differs) - set(want_damaged) - set(want_not) - {rels[15]}
        n_left = len(want_differs) + len(want_not)

        before = snapshot(src, lib)
        r = run("--verify", "--source", src, lib)
        check(
            r.returncode == 0
            and parse_verify_source_output(r.stdout).summary == (1, 0, 0, 0, 0, 1, 1, 199)
            and "--record" in r.stdout
            and "-overwrite" not in r.stdout
            and (lib / RECORD).read_bytes() == old_record,
            "without --record they are only counted, and takc names the command that records them",
            f"rc={r.returncode}, out={r.stdout[-400:]!r}",
        )

        r = record(src, lib)
        rep = parse_verify_source_output(r.stdout)
        check(r.returncode == 1, "damaged and differing originals make the exit code 1", f"rc={r.returncode}, {r.stderr[-300:]!r}")

        def as_wanted(got: dict[str, str], want: dict[str, str]) -> bool:
            return got.keys() == want.keys() and all(want[k] in got[k] for k in want)

        got_differs = reports(r.stdout, "Differs")
        got_not = reports(r.stdout, "Not recorded")
        check(as_wanted(got_differs, want_differs), "exactly the originals with other audio are named", f"{got_differs}")
        check(as_wanted(rep.damaged, want_damaged), "exactly the damaged originals are named", f"{rep.damaged}")
        check(as_wanted(got_not, want_not), "exactly the files that changed since the conversion are left out", f"{got_not}")
        check(
            rep.summary == (len(same) + len(want_damaged) + 1, len(same), 0, len(want_damaged), 0, 1, 1, n_left)
            and f"Compared with their copies: {len(same)} the same and now recorded, {len(want_differs)} different, "
            f"0 with a lossy copy, {len(want_not)} not compared" in r.stdout,
            "the counts are right",
            f"{r.stdout[-300:]!r}",
        )
        check(snapshot(src, lib) == before, "no file but the record is changed")

        new_record = (lib / RECORD).read_bytes()
        lines = content_lines(lib / RECORD)
        want_names = {copy_of(rel).relative_to(lib).as_posix(): rel for rel in same}
        wrong = [name for name in lines if name not in want_names]
        for name, ln in lines.items():
            f = ln.split("\t")
            rel = bytes.fromhex(f[1]).decode("utf-8")
            files = [(src / rel, f[2], f[11]), (lib / name, f[4], f[10])]
            if want_names.get(name) != rel or any(
                int(size) != p.stat().st_size or md5 != hashlib.md5(p.read_bytes()).hexdigest() for p, size, md5 in files
            ):
                wrong.append(name)
        check(
            new_record.startswith(old_record) and lines.keys() == want_names.keys() and not wrong,
            "the record gets the names as spelled on the disk, the sizes, and the MD5s of both files",
            f"{len(lines)} lines, wrong: {wrong[:5]}",
        )
        if not args.old_takc:
            check(all(written[name] == ln for name, ln in lines.items()), "its lines are those of a new conversion")

        r = record(src, lib)
        check(
            (lib / RECORD).read_bytes() == new_record
            and as_wanted(reports(r.stdout, "Differs"), want_differs)
            and parse_verify_source_output(r.stdout).summary == rep.summary
            and "0 the same and now recorded" in r.stdout,
            "a second run names the same files and records nothing",
            f"{r.stdout[-300:]!r}",
        )

        # The printed commands bring back the audio.
        for rel in (rels[4], rels[9]):
            cmd = rep.restore_cmds.get(rel, "")
            rr = run_shell_command(cmd, os.path.dirname(takc), work) if cmd else None
            check(
                rr is not None
                and rr.returncode == 0
                and decode_to_pcm_md5(takc, src / rel, tmp_chk, "restored") == hashlib.md5(pcm[rel]).hexdigest(),
                f"the printed command restores {Path(rel).name}",
                f"cmd={cmd!r}, err={(rr.stderr if rr else '')[:200]!r}",
            )
        check(rels[34] not in rep.restore_cmds, "no command is printed when the copy is damaged too")

        # What was recorded is checked from now on.
        victim = src / rels[40]
        flip_byte_in_file(victim, victim.stat().st_size - 10, keep_mtime=True)
        r = run("--verify", "--source", src, lib)
        rep = parse_verify_source_output(r.stdout)
        check(
            r.returncode == 1
            and rep.damaged.keys() == {rels[40]}
            and "copy still holds the audio" in rep.damaged[rels[40]]
            and rep.summary is not None
            and rep.summary[1] == len(same) - 1,
            "damage to a recorded original is found afterwards",
            f"rc={r.returncode}, {rep.damaged}, {rep.summary}",
        )

        # =====================================================================
        print("=== 2. Every direction, --prune, and a new conversion ===")
        # =====================================================================
        wav = tmp_chk / "in.wav"
        hybrid = {"tak": ["-e", "-tak", "-p0", "-lossy3", "-c"], "takx": ["-e", "-x", "-p0", "-lossy0", "-c"]}
        cases = [
            (".flac and .wav to .tak", None, ["-e", "-tak", "-p0"]),
            (".takx to .flac", ["-e", "-x", "-p0"], ["-d", "-f=flac"]),
            (".tak to .wav", ["-e", "-tak", "-p0"], ["-d", "-f=wav"]),
            (".tak with a correction file to .flac", hybrid["tak"], ["-d", "-f=flac"]),
            (".takx with a correction file to .wav", hybrid["takx"], ["-d", "-f=wav"]),
            (".takx with a correction file to .flac with -noc", hybrid["takx"], ["-d", "-noc", "-f=flac"]),
            (".tak that holds TAK-X to .flac", ["-e", "-x", "-p0"], ["-d", "-f=flac"]),
        ]
        for n, (what, make, convert) in enumerate(cases):
            c_src = work / f"case{n}_Src"
            c_lib = work / f"case{n}_Lib"
            for i in range(5):
                stem = c_src / "Disc A" / f"Song {i}"
                stem.parent.mkdir(parents=True, exist_ok=True)
                sound = make_pcm16_stereo(FRAMES, 5000 + 10 * n + i)
                if make is None:
                    write = WRITERS[4 if i % 2 else 0]
                    write[1](stem.with_suffix(write[0]), sound)
                else:
                    write_wav_16s(wav, sound)
                    r = run(*make, "-overwrite", "-q", wav, stem.with_suffix(what.split()[0]))
                    assert r.returncode == 0, r.stderr
            r = run(*convert, "-q", c_src, c_lib)
            assert r.returncode == 0, r.stderr
            written = content_lines(c_lib / RECORD)
            make_record_old(c_lib / RECORD)
            before = snapshot(c_src, c_lib)
            r = record(c_src, c_lib)
            check(
                r.returncode == 0
                and content_lines(c_lib / RECORD) == written
                and len(written) == 5
                and snapshot(c_src, c_lib) == before
                and parse_verify_source_output(r.stdout).summary == (5, 5, 0, 0, 0, 0, 0, 0),
                f"{what}: recorded as a new conversion records them",
                f"rc={r.returncode}, out={r.stdout[-300:]!r}, err={r.stderr[-200:]!r}",
            )
            r = run(*convert, "-q", c_src, c_lib)
            check(
                r.returncode == 0 and parse_summary(r.stdout)[:4] == (5, 0, 5, 0),
                f"{what}: the next run converts nothing",
                f"{r.stdout[-200:]!r}",
            )
            if n < 3:
                def outputs() -> dict[str, tuple[int, bytes]]:
                    return {p.stem: (p.stat().st_mtime_ns, p.read_bytes()) for p in (c_lib / "Disc A").iterdir()}

                want = outputs()
                for i in (1, 2):
                    old_name = next((c_src / "Disc A").glob(f"Song {i}.*"))
                    old_name.rename(old_name.with_stem(f"New {i}"))
                    want[f"New {i}"] = want.pop(f"Song {i}")
                r = run(*convert, "--prune", "-q", c_src, c_lib)
                check(
                    r.returncode == 0 and outputs() == want,
                    f"{what}: --prune moves the outputs of renamed originals",
                    f"rc={r.returncode}, out={r.stdout[-300:]!r}, err={r.stderr[-300:]!r}",
                )

        # The last case: its files are checked as what they are.
        songs = sorted((c_src / "Disc A").iterdir())
        assert all(p.suffix == ".tak" and p.read_bytes()[:4] == b"TKX2" for p in songs), songs
        songs[0].write_bytes(songs[1].read_bytes())
        flip_byte_in_file(songs[2], find_takx_audio_offset(songs[2].read_bytes()), keep_mtime=True)
        r = run("--verify", "--source", c_src, c_lib)
        rep = parse_verify_source_output(r.stdout)
        check(
            r.returncode == 1 and rep.changed_intact == {"Disc A/Song 0.tak"} and rep.damaged.keys() == {"Disc A/Song 2.tak"},
            "a changed .tak that holds TAK-X is intact, and a damaged one is damaged",
            f"rc={r.returncode}, {rep.changed_intact}, {rep.damaged}",
        )
        rr = run_shell_command(rep.restore_cmds.get("Disc A/Song 2.tak", ""), os.path.dirname(takc), work)
        check(
            rr.returncode == 0
            and songs[2].read_bytes()[:4] == b"TKX2"
            and decode_to_pcm_md5(takc, songs[2], tmp_chk, "restored_tak")
            == hashlib.md5(make_pcm16_stereo(FRAMES, 5000 + 10 * n + 2)).hexdigest(),
            "the printed command restores it as TAK-X",
            f"{rep.restore_cmds}, err={rr.stderr[:200]!r}",
        )

        # =====================================================================
        print("=== 3. Copies that do not hold the audio of the original ===")
        # =====================================================================
        for options, status, text in (
            (["-e", "-x", "-lossy2"], 0, "0 different, 1 with a lossy copy, 0 not compared"),
            (["-e", "-tak", "-p0", "-lossy2"], 1, "1 different, 0 with a lossy copy, 0 not compared"),
            (["-e", "-x", "-p0", "--pcm-bits=16"], 1, "1 different, 0 with a lossy copy, 0 not compared"),
        ):
            l_src = work / ("l_src" + options[-1])
            l_lib = work / ("l_lib" + options[1] + options[-1])
            l_src.mkdir(exist_ok=True)
            write_wav_24s(l_src / "Song.wav", FRAMES, 77)
            r = run(*options, "-q", l_src, l_lib)
            assert r.returncode == 0, r.stderr
            make_record_old(l_lib / RECORD)
            old_record = (l_lib / RECORD).read_bytes()
            r = record(l_src, l_lib)
            check(
                r.returncode == status and text in r.stdout and (l_lib / RECORD).read_bytes() == old_record,
                f"a copy made with {' '.join(options[1:])} is not recorded",
                f"rc={r.returncode}, out={r.stdout[-300:]!r}",
            )

        h_src = work / "h_src"
        h_lib = work / "h_lib"
        h_src.mkdir()
        for name in ("One.ulaw", "Two.alaw", "Three.raw"):
            (h_src / name).write_bytes(make_pcm16_stereo(FRAMES, 88))
        r = run("-e", "-x", "-p0", "--raw=8000:1:ulaw", "-q", h_src, h_lib)
        assert r.returncode == 0, r.stderr
        make_record_old(h_lib / RECORD)
        old_record = (h_lib / RECORD).read_bytes()
        r = record(h_src, h_lib)
        check(
            r.returncode == 0
            and as_wanted(reports(r.stdout, "Not recorded"), dict.fromkeys(("One.ulaw", "Two.alaw", "Three.raw"), "a file without a header"))
            and (h_lib / RECORD).read_bytes() == old_record,
            "originals without a header are not compared, and not called damaged",
            f"rc={r.returncode}, out={r.stdout[-300:]!r}",
        )

        # =====================================================================
        print("=== 4. Stopped at every step ===")
        # =====================================================================
        k_src = work / "k_src"
        k_lib = work / "k_lib"
        k_src.mkdir()
        for i in range(4):
            write_wav_16s(k_src / f"Song {i}.wav", make_pcm16_stereo(FRAMES, 6000 + i))
        r = run("-e", "-x", "-p0", "-q", k_src, k_lib)
        assert r.returncode == 0, r.stderr
        written = content_lines(k_lib / RECORD)
        make_record_old(k_lib / RECORD)
        old_record = (k_lib / RECORD).read_bytes()
        before = snapshot(k_src, k_lib)
        for step in range(1, 13):  # three for each file; the third follows the write
            (k_lib / RECORD).write_bytes(old_record)
            r = record(k_src, k_lib, stop=f"kill:{step}")
            killed = r.returncode
            r = run("--verify", "--source", k_src, k_lib)
            done = parse_verify_source_output(r.stdout).summary
            r2 = record(k_src, k_lib)
            check(
                killed == 99
                and r.returncode == 0
                and done == (step // 3, step // 3, 0, 0, 0, 0, 0, 4 - step // 3)
                and r2.returncode == 0
                and content_lines(k_lib / RECORD) == written
                and snapshot(k_src, k_lib) == before,
                f"killed at step {step}: the record is whole, and the next run records the rest",
                f"rc={killed}/{r.returncode}/{r2.returncode}, {done}, {r2.stdout[-200:]!r}",
            )
        (k_lib / RECORD).write_bytes(old_record)
        r = record(k_src, k_lib, stop="interrupt:4")
        check(
            r.returncode == 1
            and "Interrupted:" in r.stderr
            and not reports(r.stdout, "Differs")
            and not reports(r.stdout, "Damaged")
            and len(content_lines(k_lib / RECORD)) == 1,
            "Ctrl+C keeps what is recorded and calls nothing damaged",
            f"rc={r.returncode}, out={r.stdout[-300:]!r}, err={r.stderr[-200:]!r}",
        )

        if os.name == "nt" or os.geteuid() != 0:
            (k_lib / RECORD).write_bytes(old_record)
            os.chmod(k_lib / RECORD, stat.S_IRUSR)
            r = record(k_src, k_lib)
            os.chmod(k_lib / RECORD, stat.S_IRUSR | stat.S_IWUSR)
            check(
                r.returncode == 1 and "cannot write" in r.stderr and (k_lib / RECORD).read_bytes() == old_record,
                "a record that cannot be written is an error",
                f"rc={r.returncode}, err={r.stderr[-200:]!r}",
            )

        # =====================================================================
        print("=== 5. Refused options ===")
        # =====================================================================
        for wrong_args in (["--record", k_lib], ["--verify", "--record", k_lib], ["-e", "-x", "--record", k_src, k_lib]):
            r = run(*wrong_args)
            check(
                r.returncode == 1 and "--record can only be used with --verify --source" in r.stderr,
                f"refused: {' '.join(str(a) for a in wrong_args if isinstance(a, str))}",
                f"rc={r.returncode}, err={r.stderr[-200:]!r}",
            )

        # =====================================================================
        print("=== 6. Originals that only FFmpeg reads ===")
        # =====================================================================
        if ffmpeg is None:
            print("  [SKIP] ffmpeg not on PATH")
        else:
            f_src = work / "f_src"
            f_lib = work / "f_lib"
            f_src.mkdir()
            for i in range(3):
                write_wav_16s(wav, make_pcm16_stereo(8 * FRAMES, 7000 + i))
                subprocess.run([ffmpeg, "-v", "error", "-y", "-i", wav, "-c:a", "wavpack", f_src / f"Song {i}.wv"], check=True)
            r = run("-e", "-x", "-p0", "-q", f_src, f_lib)
            assert r.returncode == 0, r.stderr
            written = content_lines(f_lib / RECORD)
            make_record_old(f_lib / RECORD)
            old_record = (f_lib / RECORD).read_bytes()
            empty = work / "no_programs"
            empty.mkdir()
            r = record(f_src, f_lib, path=str(empty))
            check(
                r.returncode == 0
                and len(reports(r.stdout, "Not recorded")) == 3
                and not reports(r.stdout, "Damaged")
                and "FFmpeg executable not found" in r.stdout
                and (f_lib / RECORD).read_bytes() == old_record,
                "without FFmpeg they are not compared, and nothing is called damaged",
                f"rc={r.returncode}, out={r.stdout[-400:]!r}, err={r.stderr[-200:]!r}",
            )
            hurt = f_src / "Song 1.wv"
            flip_byte_in_file(hurt, hurt.stat().st_size // 2, keep_mtime=True)
            r = record(f_src, f_lib)
            check(
                r.returncode == 1
                and reports(r.stdout, "Damaged").keys() == {"Song 1.wv"}
                and content_lines(f_lib / RECORD) == {k: v for k, v in written.items() if k != "Song 1.takx"},
                "with FFmpeg the damaged one is named and the others are recorded",
                f"rc={r.returncode}, out={r.stdout[-400:]!r}, err={r.stderr[-200:]!r}",
            )

    print(f"\nSUMMARY [folder_record_suite]: PASS={counts['passed']}, FAIL={counts['failed']}, TOTAL={counts['passed'] + counts['failed']}")
    return 0 if counts["failed"] == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
