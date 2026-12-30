#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""End-to-end tests of `takc --verify --source <music> --restore <library>` against the rules in README.md: which
damaged originals come back from their copies, that all others are named with the reason, and that no file is lost,
wherever the program is ended and also when it runs twice at once.

Works with an unpacked packaged takc: pass `--takc <path>` or set `TAKC_BIN`. Needs only the Python standard library.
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
import time
from pathlib import Path

from test_flac_cuesheet import extract_flac_blocks, write_flac_with_blocks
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
from test_folder_record import reports
from test_folder_source import (
    FOLDERS,
    RECORD,
    decode_to_pcm_md5,
    edit_file,
    find_flac_audio_offset,
    find_tak_audio_offset,
    find_takx_audio_offset,
    flip_byte_in_file,
    run_shell_command,
)

FRAMES = 1500
STOPPED = 99  # exit code of a program that TAKC_TEST_STOP ended
FIND_AUDIO = {".flac": find_flac_audio_offset, ".tak": find_tak_audio_offset, ".takx": find_takx_audio_offset}


def damage(path: Path) -> bytes:
    """Flips a byte of the audio and keeps the date, as a failing disk does. Returns the damaged file."""
    data = path.read_bytes()
    find = FIND_AUDIO.get(path.suffix)
    flip_byte_in_file(path, find(data) if find else len(data) - 101, keep_mtime=True)
    return path.read_bytes()


def contents(*roots: Path) -> dict[str, bytes]:
    return {str(p): p.read_bytes() for root in roots for p in root.rglob("*") if p.is_file() and p.name != RECORD}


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

    def start(*cli_args: object, stop: str = "", links: bool = True) -> subprocess.Popen[str]:
        env = dict(os.environ)
        if stop:
            env["TAKC_TEST_STOP"] = stop
        if not links:
            env["TAKC_TEST_NO_HARD_LINKS"] = "1"
        return subprocess.Popen(
            [takc, *map(str, cli_args)],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            env=env,
        )

    def run(*cli_args: object, stop: str = "", links: bool = True) -> subprocess.CompletedProcess[str]:
        p = start(*cli_args, stop=stop, links=links)
        out, err = p.communicate()
        return subprocess.CompletedProcess(p.args, p.returncode, out, err)

    def restore(src: Path, lib: Path, *more: str, stop: str = "", links: bool = True) -> subprocess.CompletedProcess[str]:
        return run("--verify", "--source", src, "--restore", *more, lib, stop=stop, links=links)

    def convert(*cli_args: object) -> None:
        r = run(*cli_args, "-q")
        assert r.returncode == 0, r.stderr

    def output_of(r: subprocess.CompletedProcess[str]) -> str:
        return f"rc={r.returncode}, out={r.stdout[-700:]!r}, err={r.stderr[-300:]!r}"

    with tempfile.TemporaryDirectory(prefix="takx_restore_") as td:
        work = Path(td)
        tmp_chk = work / "tmp_chk"
        tmp_chk.mkdir()

        # =====================================================================
        print("=== 1. 200 originals in both directions ===")
        # =====================================================================
        wav_tmp = work / "in.wav"
        tak_tmp = work / "in.tak"
        for name, encode, exts, copy_ext, out_args in (
            ("to .takx", ("-e", "-x", "-p0"), [".wav", ".flac", ".tak", ".wav", ".flac", ".tak", ".aiff", ".caf", ".au", ".flac"], ".takx", []),
            ("to .flac", ("-d", "-f=flac"), [".takx", ".tak", ".takx"], ".flac", ["-x", "-tak"]),
        ):
            print(f"--- {name} ---")
            src = work / f"Music {copy_ext}"
            lib = work / f"Library {copy_ext}"
            pcm: dict[str, bytes] = {}
            rels: list[str] = []
            pictures: dict[str, bytes] = {}
            for i in range(120 if copy_ext == ".takx" else 80):
                ext = exts[i % len(exts)]
                rel = f"{FOLDERS[i % 7 % 5]}/Track_{i:03d} $a & b{ext}"
                path = src / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                samples = make_pcm16_stereo(FRAMES, 9000 + i + (500 if copy_ext == ".flac" else 0))
                pcm[rel] = samples
                rels.append(rel)
                if ext == ".flac":
                    png = make_minimal_png(2, 2, i)
                    pictures[rel] = png
                    write_flac_with_blocks(path, samples, [("TITLE", f"Song {i} é")], [], [build_picture_block(3, "image/png", "", 2, 2, 24, 0, png)])
                elif ext in (".tak", ".takx"):
                    write_wav_16s(wav_tmp, samples)
                    # Every tenth .tak holds no MD5 of its audio
                    md5 = [] if ext == ".tak" and i % 10 == 2 else ["-md5"]
                    convert("-e", "-tak" if ext == ".tak" else "-x", "-p0", *md5, "-overwrite", "-tt", f"TITLE=Song {i}", wav_tmp, path)
                elif ext == ".wav":
                    write_wav_16s(path, samples)
                    if i % 20 == 0:  # another chunk after the audio
                        data = bytearray(path.read_bytes() + b"LIST\x04\x00\x00\x00INFO")
                        data[4:8] = (len(data) - 8).to_bytes(4, "little")
                        path.write_bytes(bytes(data))
                elif i % 20 < 10:  # as takc writes them
                    write_wav_16s(wav_tmp, samples)
                    convert("-e", "-x", "-p0", "-overwrite", wav_tmp, tak_tmp)
                    convert("-d", "-overwrite", f"-f={ext[1:]}", tak_tmp, path)
                else:
                    {".aiff": write_aiff_16s, ".caf": write_caf_16s, ".au": write_au_16s}[ext](path, samples)
            convert(*encode, src, lib)

            def copy_of(rel: str, lib: Path = lib, copy_ext: str = copy_ext) -> Path:
                return lib / Path(rel).with_suffix(copy_ext)

            good = {rel: (src / rel).read_bytes() for rel in rels}
            hurt: dict[str, bytes] = {}
            want_not: dict[str, str] = {}
            for i, rel in enumerate(rels):
                path = src / rel
                if i % 6 == 5:
                    continue  # stays whole
                if i % 40 == 24:  # somebody edited it, and then it was damaged
                    edit_file(path, FIND_AUDIO.get(path.suffix, lambda data: len(data) - 101)(good[rel]), b"\x00\xff\x00\xff")
                    if path.suffix in FIND_AUDIO:
                        want_not[rel] = "its date or size is not the recorded one"
                    continue
                hurt[rel] = damage(path)
                if path.suffix == ".tak" and i % 10 == 2:
                    want_not[rel] = "holds no MD5 of its audio"
                elif i % 40 == 7:
                    damage(copy_of(rel))
                    want_not[rel] = "copy no longer matches"
                elif path.suffix in (".aiff", ".caf", ".au"):
                    again = work / f"again{path.suffix}"
                    convert("-d", "-overwrite", copy_of(rel), again)
                    if again.read_bytes() != good[rel]:
                        want_not[rel] = "not the same file"
            edited = [rel for i, rel in enumerate(rels) if i % 6 != 5 and i % 40 == 24]
            want = {rel for rel in hurt if rel not in want_not}
            before = contents(src, lib)
            record_before = (lib / RECORD).read_bytes()

            r = restore(src, lib, "--dry-run")
            would = reports(r.stdout, "Would restore")
            check(
                r.returncode == 1
                and would.keys() == want
                and reports(r.stdout, "Damaged").keys() == want_not.keys()
                and "Dry run: nothing was written." in r.stdout
                and contents(src, lib) == before
                and (lib / RECORD).read_bytes() == record_before,
                "--dry-run names the same files and writes nothing",
                output_of(r),
            )

            r = run("--verify", "--source", src, lib)
            check(
                r.returncode == 1 and "--restore" in r.stdout and reports(r.stdout, "Damaged").keys() == want | want_not.keys(),
                "the check without --restore names the command that puts them back",
                output_of(r),
            )

            r = restore(src, lib)
            got = reports(r.stdout, "Restored")
            got_not = reports(r.stdout, "Damaged")
            kinds = {ext: sum(rel.endswith(ext) for rel in got) for ext in sorted(set(exts))}
            check(
                r.returncode == 1 and got.keys() == want,
                f"exactly the {len(want)} originals that can be proven are restored: {kinds}",
                f"missing {sorted(want - got.keys())[:4]}, extra {sorted(got.keys() - want)[:4]}, {got_not}",
            )
            check(
                got_not.keys() == want_not.keys() and all(want_not[rel] in got_not[rel] for rel in want_not),
                f"the {len(want_not)} others are named with the reason",
                f"{got_not}, want {want_not}",
            )
            check(
                all((src / rel).read_bytes() == good[rel] for rel in want if (src / rel).suffix not in FIND_AUDIO),
                "files without an MD5 of their audio are the same byte for byte",
            )
            check(
                all(
                    decode_to_pcm_md5(takc, src / rel, tmp_chk, "restored") == hashlib.md5(pcm[rel]).hexdigest()
                    for rel in want
                    if (src / rel).suffix in FIND_AUDIO
                ),
                "the others have the same audio",
            )
            tag_errors = []
            for rel in sorted(want):
                path = src / rel
                title = f"Song {int(path.name[6:9])}"
                if path.suffix == ".flac":
                    tags, _, pics = extract_flac_blocks(path)
                    if ("TITLE", title + " é") not in tags or len(pics) != 1 or not pics[0].endswith(pictures[rel]):
                        tag_errors.append(rel)
                elif path.suffix in (".tak", ".takx") and title not in run("-fi", path).stdout:
                    tag_errors.append(rel)
            check(not tag_errors, "tags and pictures come back", str(tag_errors[:4]))
            after = contents(src, lib)
            check(
                all(after.get(str(src / rel) + ".damaged") == hurt[rel] for rel in want)
                and len(after) == len(before) + len(want)
                and all(after[str(src / rel)] == before[str(src / rel)] for rel in rels if rel not in want)
                and all(after[str(copy_of(rel))] == before[str(copy_of(rel))] for rel in rels),
                "every damaged file is kept as .damaged, and no other file changes",
            )
            failed = [
                rel
                for rel, why in got_not.items()
                if "not the same file" in why or "holds no MD5" in why
                for cmd in [next((r.stdout.splitlines()[k + 1] for k, ln in enumerate(r.stdout.splitlines()) if ln.replace(os.sep, "/").startswith(f"Damaged: {rel} ")), "")]
                if not cmd.startswith("  Restore: ")
                or "-overwrite" in cmd
                or run_shell_command(cmd.split(": ", 1)[1], os.path.dirname(takc), work).returncode != 0
                or decode_to_pcm_md5(takc, (src / rel).with_suffix(".restored" + (src / rel).suffix), tmp_chk, "beside") != hashlib.md5(pcm[rel]).hexdigest()
            ]
            check(not failed, "where the proof fails, the printed command writes the audio to a new name", str(failed[:3]))
            for p in src.rglob("*.restored.*"):
                p.unlink()

            for rel in {*want_not, *edited}:
                (src / rel).unlink()
            r = restore(src, lib)
            check(
                r.returncode == 0 and not reports(r.stdout, "Restored") and "0 restored" in r.stdout,
                "a second run finds nothing to do",
                output_of(r),
            )
            r = run(*encode, src, lib)
            check(
                r.returncode == 0 and parse_summary(r.stdout)[1:4] == (0, len(rels) - len({*want_not, *edited}), 0),
                "the next conversion leaves all copies alone",
                output_of(r),
            )

        # =====================================================================
        print("=== 2. Ended at each step ===")
        # =====================================================================
        k_src = work / "k_src"
        k_lib = work / "k_lib"
        k_pcm = {"a.wav": make_pcm16_stereo(FRAMES, 41), "b.flac": make_pcm16_stereo(FRAMES, 42), "c.wav": make_pcm16_stereo(FRAMES, 43)}

        def set_up() -> dict[str, bytes]:
            for root in (k_src, k_lib):
                shutil.rmtree(root, ignore_errors=True)
            k_src.mkdir()
            for name, samples in k_pcm.items():
                if name.endswith(".wav"):
                    write_wav_16s(k_src / name, samples)
                else:
                    write_flac_with_blocks(k_src / name, samples, [("TITLE", "B")], [], [])
            convert("-e", "-x", "-p0", k_src, k_lib)
            return {name: damage(k_src / name) for name in ("a.wav", "b.flac")}

        def is_whole(path: Path, samples: bytes) -> bool:
            return path.is_file() and decode_to_pcm_md5(takc, path, tmp_chk, "whole") == hashlib.md5(samples).hexdigest()

        for links in (True, False):
            errors: list[str] = []
            steps = 0
            for prune in (False, True):
                for step in range(1, 40):
                    damaged = set_up()
                    r = restore(k_src, k_lib, stop=f"kill:{step}", links=links)
                    if r.returncode != STOPPED:
                        assert step > 10, output_of(r)
                        break
                    steps += 1
                    where = f"step {step}{' and --prune' if prune else ''}: "
                    left = contents(k_src).values()
                    if not all(data in left for data in damaged.values()):
                        errors.append(where + "a damaged file is lost")
                    if prune:
                        r = run("-e", "-x", "-p0", "-q", "--prune", k_src, k_lib)
                        if not all(is_whole(k_lib / Path(name).with_suffix(".takx"), k_pcm[name]) for name in k_pcm):
                            errors.append(where + "a good copy is gone: " + output_of(r))
                    r = restore(k_src, k_lib, links=links)
                    names = {p.name for p in k_src.iterdir() if ".takc_tmp_" not in p.name}
                    if r.returncode != 0 or not all(is_whole(k_src / name, k_pcm[name]) for name in k_pcm):
                        errors.append(where + "the next run does not finish: " + output_of(r))
                    if names != {*k_pcm, "a.wav.damaged", "b.flac.damaged"}:
                        errors.append(where + str(names))
                    r = run("-e", "-x", "-p0", k_src, k_lib)
                    if parse_summary(r.stdout)[:4] != (3, 0, 3, 0):
                        errors.append(where + "the record is not up to date: " + output_of(r))
            check(not errors, f"ended at {steps} places {'with' if links else 'without'} hard links: no file is lost, and the next run finishes", "; ".join(errors[:3]))

        set_up()
        r = restore(k_src, k_lib, stop="interrupt:restore")
        check(
            r.returncode == 1 and "Interrupted:" in r.stderr and not reports(r.stdout, "Damaged") and {p.name for p in k_src.iterdir()} == {*k_pcm},
            "Ctrl+C leaves everything as it was",
            output_of(r),
        )

        # =====================================================================
        print("=== 3. Two at once ===")
        # =====================================================================
        for links in (True, False):
            for point in ("restore", "keep", "kept"):
                damaged = set_up()
                flag = work / f"go_{point}_{links}"
                first = start("--verify", "--source", k_src, "--restore", k_lib, stop=f"wait:{point}:{flag}", links=links)
                deadline = time.monotonic() + 60
                while not Path(str(flag) + ".reached").exists() and first.poll() is None and time.monotonic() < deadline:
                    time.sleep(0.01)
                second = restore(k_src, k_lib, links=links)
                flag.touch()
                out, err = first.communicate()
                r = restore(k_src, k_lib, links=links)
                left = contents(k_src).values()
                check(
                    first.returncode == second.returncode == r.returncode == 0
                    and all(is_whole(k_src / name, k_pcm[name]) for name in k_pcm)
                    and all(data in left for data in damaged.values())
                    and all(is_whole(k_lib / Path(name).with_suffix(".takx"), k_pcm[name]) for name in k_pcm),
                    f"a second takc while the first one is at '{point}'{'' if links else ' without hard links'}",
                    f"first {first.returncode} {out[-300:]!r} {err[-200:]!r}; second {output_of(second)}; then {output_of(r)}",
                )

        for links in (True, False):
            damaged = set_up()
            flag = work / f"go_new_{links}"
            first = start("--verify", "--source", k_src, "--restore", k_lib, stop=f"wait:kept:{flag}", links=links)
            deadline = time.monotonic() + 60
            while not Path(str(flag) + ".reached").exists() and first.poll() is None and time.monotonic() < deadline:
                time.sleep(0.01)
            (k_src / "new").write_bytes(b"somebody else's file")
            os.replace(k_src / "new", k_src / "a.wav")
            flag.touch()
            out, err = first.communicate()
            check(
                first.returncode == 1
                and (k_src / "a.wav").read_bytes() == b"somebody else's file"
                and (k_src / "a.wav.damaged").read_bytes() == damaged["a.wav"]
                and "another file has its name now" in out
                and is_whole(k_src / "b.flac", k_pcm["b.flac"])
                and {p.name for p in k_src.iterdir()} == {*k_pcm, "a.wav.damaged", "b.flac.damaged"},
                f"a file that gets the original's name meanwhile stays{'' if links else ', without hard links'}",
                f"{first.returncode} {out[-500:]!r} {err[-200:]!r}",
            )

        set_up()
        write_flac_with_blocks(k_src / "b.flac", k_pcm["b.flac"], [("TITLE", "B")], [], [])
        data = bytearray((k_src / "b.flac").read_bytes())
        data[21] &= 0xF0  # the lower 36 bits of the eight bytes at 18 are the number of samples
        data[22:26] = bytes(4)
        (k_src / "b.flac").write_bytes(data)
        shutil.rmtree(k_lib)
        convert("-e", "-x", "-p0", k_src, k_lib)
        damage(k_src / "b.flac")
        r = restore(k_src, k_lib)
        check(
            r.returncode == 0 and is_whole(k_src / "b.flac", k_pcm["b.flac"]) and "1 restored" in r.stdout,
            "a .flac that does not say how many samples it has is restored",
            output_of(r),
        )

        damaged = set_up()
        both = [start("--verify", "--source", k_src, "--restore", k_lib) for _ in range(2)]
        for p in both:
            p.communicate()
        r = restore(k_src, k_lib)
        left = contents(k_src).values()
        check(
            r.returncode == 0 and all(is_whole(k_src / name, k_pcm[name]) for name in k_pcm) and all(data in left for data in damaged.values()),
            "two takc started together",
            output_of(r),
        )

        # =====================================================================
        print("=== 4. What is not restored ===")
        # =====================================================================
        n_src = work / "n_src"
        n_lib = work / "n_lib"
        n_src.mkdir()
        for name in ("in_use.wav", "read_only.wav", "good.wav", "other.wav"):
            write_wav_16s(n_src / name, make_pcm16_stereo(FRAMES, len(name)))
        convert("-e", "-x", "-p0", n_src, n_lib)
        damage(n_src / "read_only.wav")
        os.chmod(n_src / "read_only.wav", stat.S_IRUSR)
        before = contents(n_src)
        holder = None
        may_deny = os.name == "nt" or os.geteuid() != 0
        if os.name == "nt":
            import ctypes

            create = ctypes.windll.kernel32.CreateFileW
            create.restype = ctypes.c_void_p
            create.argtypes = [ctypes.c_wchar_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p]
            holder = create(str(n_src / "in_use.wav"), 0x80000000, 0, None, 3, 0, None)
        elif may_deny:
            os.chmod(n_src / "in_use.wav", 0)
        r = restore(n_src, n_lib)
        if holder is not None:
            ctypes.windll.kernel32.CloseHandle(ctypes.c_void_p(holder))
        os.chmod(n_src / "in_use.wav", stat.S_IRUSR | stat.S_IWUSR)
        os.chmod(n_src / "read_only.wav", stat.S_IRUSR | stat.S_IWUSR)
        not_checked = reports(r.stdout, "Not checked")
        check(
            r.returncode == 1
            and contents(n_src) == before
            and "it is read-only" in reports(r.stdout, "Damaged").get("read_only.wav", "")
            and reports(r.stdout, "Damaged").keys() == {"read_only.wav"}
            and (not may_deny or (not_checked.keys() == {"in_use.wav"} and "1 that cannot be opened" in r.stdout)),
            "a read-only original, and one that cannot be opened, which is not called damaged",
            output_of(r),
        )
        if os.name != "nt":
            (n_src / "read_only.wav").rename(work / "elsewhere.wav")
            (n_src / "read_only.wav").symlink_to(work / "elsewhere.wav")
            r = restore(n_src, n_lib)
            check(
                r.returncode == 1 and "it is a link" in reports(r.stdout, "Damaged").get("read_only.wav", "") and (n_src / "read_only.wav").is_symlink(),
                "an original that is a link",
                output_of(r),
            )

        l_src = work / "l_src"
        l_lib = work / "l_lib"
        l_src.mkdir()
        write_wav_16s(l_src / "l.wav", make_pcm16_stereo(FRAMES, 71))
        convert("-e", "-x", "-lossy2", l_src, l_lib)
        damage(l_src / "l.wav")
        before = contents(l_src, l_lib)
        r = restore(l_src, l_lib)
        check(
            r.returncode == 1 and "lossy" in reports(r.stdout, "Damaged").get("l.wav", "") and contents(l_src, l_lib) == before,
            "an original with a lossy copy",
            output_of(r),
        )

        c_src = work / "c_src"
        c_lib = work / "c_lib"
        c_src.mkdir()
        write_wav_16s(wav_tmp, make_pcm16_stereo(FRAMES, 72))
        convert("-e", "-x", "-lossy2", "-c", wav_tmp, c_src / "with_correction.takx")
        convert("-e", "-x", "-lossy2", wav_tmp, c_src / "lossy.takx")
        convert("-d", "-f=flac", c_src, c_lib)
        for name in ("with_correction.takx", "lossy.takx"):
            damage(c_src / name)
        before = contents(c_src, c_lib)
        r = restore(c_src, c_lib)
        damaged_names = reports(r.stdout, "Damaged")
        check(
            r.returncode == 1
            and damaged_names.keys() == {"with_correction.takx", "lossy.takx"}
            and "correction file" in damaged_names["with_correction.takx"]
            and contents(c_src, c_lib) == before,
            "a source with a correction file, and a lossy one",
            output_of(r),
        )

        # =====================================================================
        print("=== 5. .wav copies, older libraries, and options ===")
        # =====================================================================
        w_src = work / "w_src"
        w_lib = work / "w_lib"
        w_src.mkdir()
        w_pcm = make_pcm16_stereo(FRAMES, 81)
        write_wav_16s(wav_tmp, w_pcm)
        convert("-e", "-x", "-p0", "-tt", "TITLE=From the damaged file", wav_tmp, w_src / "tagged.takx")
        convert("-e", "-tak", "-p0", "-md5", wav_tmp, w_src / "plain.tak")
        convert("-d", w_src, w_lib)
        for name in ("tagged.takx", "plain.tak"):
            damage(w_src / name)
        r = restore(w_src, w_lib)
        check(
            r.returncode == 0
            and "From the damaged file" in run("-fi", w_src / "tagged.takx").stdout
            and "without tags" in reports(r.stdout, "Restored").get("plain.tak", "")
            and all(is_whole(w_src / name, w_pcm) for name in ("tagged.takx", "plain.tak")),
            "tags that a .wav copy does not hold come from the damaged file",
            output_of(r),
        )
        convert("-d", "-overwrite", w_src / "tagged.takx", wav_tmp)
        check(read_wav_pcm(wav_tmp) == w_pcm, "a restored .takx decodes to its audio")

        set_up()
        lines = (k_lib / RECORD).read_bytes().splitlines(keepends=True)
        (k_lib / RECORD).write_bytes(b"".join(ln for ln in lines if ln.count(b"\t") != 11))  # as takc 2.14.0 wrote it
        r = restore(k_src, k_lib, "--record")
        check(
            r.returncode == 1
            and reports(r.stdout, "Restored").keys() == {"b.flac"}
            and "a.wav" in {**reports(r.stdout, "Differs"), **reports(r.stdout, "Damaged")}
            and is_whole(k_src / "b.flac", k_pcm["b.flac"]),
            "with --record, a damaged .flac of an older library comes back",
            output_of(r),
        )

        set_up()
        record = (k_lib / RECORD).read_bytes()
        if os.name == "nt" or os.geteuid() != 0:
            os.chmod(k_lib / RECORD, stat.S_IRUSR)
            before = contents(k_src)
            r = restore(k_src, k_lib)
            os.chmod(k_lib / RECORD, stat.S_IRUSR | stat.S_IWUSR)
            check(
                r.returncode == 1 and "nothing was restored" in r.stderr and contents(k_src) == before and (k_lib / RECORD).read_bytes() == record,
                "nothing is restored when the record cannot be written",
                output_of(r),
            )
        for wrong_args, message in (
            (["--restore", k_lib], "--restore can only be used with --verify --source"),
            (["--verify", "--restore", k_lib], "--restore can only be used with --verify --source"),
            (["--verify", "--source", k_src, "--dry-run", k_lib], "--dry-run only with --restore"),
            (["--verify", "--source", k_src, "--restore", "--prune", k_lib], "no --prune"),
        ):
            r = run(*wrong_args)
            check(r.returncode == 1 and message in r.stderr, f"refused: {' '.join(a for a in wrong_args if isinstance(a, str))}", output_of(r))

    total = counts["passed"] + counts["failed"]
    print(f"\nSUMMARY [folder_restore_suite]: PASS={counts['passed']}, FAIL={counts['failed']}, TOTAL={total}")
    return 0 if counts["failed"] == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
