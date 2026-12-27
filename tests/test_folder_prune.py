#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""End-to-end tests of a converted folder that follows its source: named outputs, --prune, and moved sources.

What must be left in the output folder is worked out by `oracle()` below, from the rules in README.md ("When Sources
Are Moved, Renamed, or Deleted"), not from what takc prints. Works with a packaged takc: pass `--takc <path>` or set
`TAKC_BIN`. Needs only the standard library.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import random
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import unicodedata
from dataclasses import dataclass, field
from pathlib import Path

from test_flac_cuesheet import write_flac_with_blocks
from test_folder_convert import parse_summary, read_wav_pcm, resolve_takc, write_wav_16s

FOLDERS = ["日本語/アルバム一", "Cafe_Été/Disque_1", "Кириллица/Треки", "Ελληνικά/Μουσική", "Album_Ü_ñ/CD_02"]
FRAMES = 1500  # of every file, so that sizes tell nothing
RECORD = ".takc_state.tsv"
STOPPED = 99  # exit code of a program that TAKC_TEST_STOP ended


@dataclass
class Expected:
    moves: dict[str, str] = field(default_factory=dict)  # new output -> old output
    deleted: set[str] = field(default_factory=set)
    kept: set[str] = field(default_factory=set)
    converted: set[str] = field(default_factory=set)  # outputs
    unchanged: set[str] = field(default_factory=set)


def output_name(source: str, ext: str) -> str:
    return source.rsplit(".", 1)[0] + ext


def oracle(before: dict[str, bytes], after: dict[str, bytes], ext: str, changed: set[str]) -> Expected:
    """What a run with --prune does, by the rules in README.md.

    `before` and `after` are the sources (path below the input folder -> audio) of the run that wrote the outputs and
    of this run; `changed` are the outputs that somebody changed in between.
    """
    source_of = {output_name(s, ext): s for s in before}
    needed = {output_name(s, ext) for s in after}
    orphans = sorted(o for o, s in source_of.items() if s not in after and o not in needed)
    want = Expected()
    for source in sorted(after):
        out = output_name(source, ext)
        if source in before and before[source] == after[source]:
            want.unchanged.add(out)
            continue
        same = [
            o
            for o in orphans
            if o not in changed
            and o not in want.moves.values()
            and before[source_of[o]] == after[source]
            and source_of[o].rsplit(".", 1)[1] == source.rsplit(".", 1)[1]
        ]
        if same and out not in source_of:
            want.moves[out] = same[0]
        else:
            want.converted.add(out)
    rest = {o for o in orphans if o not in want.moves.values()}
    want.kept = rest & changed
    want.deleted = rest - changed
    return want


def tree(root: Path) -> dict[str, bytes]:
    """Every file below `root` (path with "/" -> content), without takc's record."""
    return {p.relative_to(root).as_posix(): p.read_bytes() for p in root.rglob("*") if p.is_file() and p.name != RECORD}


def snapshot(root: Path) -> dict[str, tuple[int, int, bytes]]:
    out = {}
    for p in root.rglob("*"):
        st = p.lstat()
        is_file = stat.S_ISREG(st.st_mode)
        out[p.relative_to(root).as_posix()] = (st.st_mode, st.st_mtime_ns if is_file else 0, p.read_bytes() if is_file else b"")
    return out


def record_key(name: str) -> str:
    return "".join(c.lower() if os.name == "nt" and c.isascii() else c for c in name)


def record_lines(out: Path) -> list[list[str]]:
    return [ln.split("\t") for ln in (out / RECORD).read_text(encoding="utf-8").splitlines()[1:]]


def recorded(out: Path) -> set[str]:
    """The outputs that the record names, in the form that takc 2.14.0 reads."""
    return {bytes.fromhex(f[0]).decode("utf-8") for f in record_lines(out) if len(f) in (9, 11)}


def lines_with(prefix: str, text: str) -> list[str]:
    """The names behind `prefix`, with "/" and without a reason in parentheses."""
    names = [ln[len(prefix) :].replace("\\", "/") for ln in text.splitlines() if ln.startswith(prefix)]
    return sorted(re.sub(r" \([^()]*\)$", "", name) for name in names)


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
    rng = random.Random(2150)

    def check(cond: bool, label: str, detail: str = "") -> None:
        counts["passed" if cond else "failed"] += 1
        print(f"  [{'PASS' if cond else 'FAIL'}] {label}" + (f" ({detail})" if detail and not cond else ""))

    def run(*args: object, stop: str = "") -> subprocess.CompletedProcess[str]:
        env = {**os.environ, "TAKC_TEST_STOP": stop} if stop else dict(os.environ)
        return subprocess.run(
            [takc, *map(str, args)], stdin=subprocess.DEVNULL, capture_output=True, text=True, encoding="utf-8", errors="replace", env=env
        )

    def pcm() -> bytes:
        return rng.randbytes(4 * FRAMES)

    clock = [1_700_000_000]

    def write_source(path: Path, audio: bytes) -> None:
        """A source file with a time of its own, as different recordings have."""
        path.parent.mkdir(parents=True, exist_ok=True)
        if path.suffix == ".flac":
            write_flac_with_blocks(path, audio, [("TITLE", hashlib.md5(audio).hexdigest())], [], [])
        elif path.suffix == ".wav":
            write_wav_16s(path, audio)
        else:
            wav = path.with_name(path.name + ".tmp.wav")
            write_wav_16s(wav, audio)
            r = run("-e", "-tak" if path.suffix == ".tak" else "-x", "-p0", "-q", "-overwrite", wav, path)
            wav.unlink()
            assert r.returncode == 0, r.stderr
        clock[0] += 7
        os.utime(path, (clock[0], clock[0]))

    def prune_summary(text: str) -> tuple[int, int, int]:
        m = re.search(r"^Pruned: (\d+) (?:to move|moved), (\d+) (?:to delete|deleted), (\d+) (?:to keep|kept)$", text, re.M)
        return tuple(int(g) for g in m.groups()) if m else (-1, -1, -1)  # type: ignore[return-value]

    def audio_of(out: Path, scratch: Path) -> dict[str, bytes]:
        """The MD5 of the audio of every output, without its extension."""
        flacs = {p.relative_to(out).as_posix()[:-5]: p.read_bytes()[26:42] for p in out.rglob("*.flac")}
        if flacs:
            return flacs
        shutil.rmtree(scratch, ignore_errors=True)
        r = run("-d", "-q", out, scratch)
        assert r.returncode == 0, r.stderr
        return {p.relative_to(scratch).as_posix()[:-4]: hashlib.md5(read_wav_pcm(p)).digest() for p in scratch.rglob("*.wav")}

    def write_sources(root: Path, files: dict[str, bytes], scratch: Path) -> None:
        """Like write_source() for many files; .takx and .tak files are made by two folder conversions."""
        for ext, options in ((".takx", ["-x"]), (".tak", ["-tak"])):
            some = {n: a for n, a in files.items() if n.endswith(ext)}
            shutil.rmtree(scratch, ignore_errors=True)
            for name, audio in some.items():
                wav = scratch / output_name(name, ".wav")
                wav.parent.mkdir(parents=True, exist_ok=True)
                write_wav_16s(wav, audio)
            if some:
                r = run("-e", *options, "-p0", "-q", scratch, root)
                assert r.returncode == 0, r.stderr
                (root / RECORD).unlink()
                for name in some:
                    clock[0] += 7
                    os.utime(root / name, (clock[0], clock[0]))
        for name, audio in files.items():
            if not name.endswith((".takx", ".tak")):
                write_source(root / name, audio)

    with tempfile.TemporaryDirectory(prefix="takx_prune_") as tmp_str:
        tmp = Path(tmp_str)
        directions = {
            ".takx": ("-e: .wav and .flac to .takx", (".wav", ".flac"), ["-e", "-x", "-p0"]),
            ".flac": ("-d: .takx and .tak to .flac", (".takx", ".tak"), ["-d", "-f=flac"]),
        }

        for ext, (title, suffixes, options) in directions.items():
            print(f"\n=== {title}: 200 files, moved, renamed, deleted, and changed ===")
            work = tmp / f"many{ext}"
            src, out, scratch = work / "source", work / "output", work / "scratch"
            before = {f"{FOLDERS[i % 5]}/{i:03d} Tön{suffixes[i % 4 == 3]}": pcm() for i in range(200)}
            names = [[n for n in before if n.startswith(f + "/")] for f in FOLDERS]
            twins = [[n for n in names[0][24:] if n.endswith(suffixes[0])][i : i + 2] for i in (0, 2, 4)]
            for one, other in twins:
                before[other] = before[one]
            write_sources(src, before, scratch)
            r = run(*options, src, out)
            check(r.returncode == 0 and parse_summary(r.stdout)[:4] == (200, 200, 0, 0), "200 files converted", r.stdout + r.stderr[:300])
            check(recorded(out) == {record_key(o) for o in tree(out)} and len(tree(out)) == 200, "the record names the 200 outputs")
            full = [f for f in record_lines(out) if len(f) == 12]
            check(len(full) == 200 and len(record_lines(out)) == 400, "it has one line for takc 2.14.0 and one with checksums for each")

            after = dict(before)

            def move(old: str, new: str) -> None:
                after[new] = after.pop(old)
                (src / new).parent.mkdir(parents=True, exist_ok=True)
                assert not (src / new).exists()
                (src / old).rename(src / new)

            def delete(name: str) -> None:
                del after[name]
                (src / name).unlink()

            def write(name: str) -> None:
                after[name] = pcm()
                write_source(src / name, after[name])

            for n in names[0][:8]:
                move(n, "Neu/Ordner/" + n.rsplit("/", 1)[1])
            for n in names[0][8:14]:
                move(n, FOLDERS[1] + "/" + n.rsplit("/", 1)[1])
            for n in names[1][:10]:
                move(n, n.replace(" Tön", " (live) ♪"))
            for n in names[1][10:16]:
                delete(n)
            for n in names[2]:  # a renamed folder
                move(n, n.replace("Треки", "Песни"))
            shutil.rmtree(src / "Кириллица/Треки")
            for n in names[3][:12]:
                delete(n)
            for n in names[3][12:17]:
                write(n)
            for n in names[3][17:20]:  # edited and renamed: not the same content any more
                move(n, n.replace(" Tön", " neu"))
                write(n.replace(" Tön", " neu"))
            alike = [n for n in names[3][20:] if n.endswith(suffixes[0])]
            move(alike[0], "swap")
            move(alike[1], alike[0])
            move("swap", alike[1])
            move(alike[3], "Neu/chain" + suffixes[0])  # and another file takes its name
            move(alike[2], alike[3])
            for n in names[4]:  # a deleted folder
                delete(n)
            shutil.rmtree(src / "Album_Ü_ñ")
            move(twins[0][0], "Neu/twin 1" + suffixes[0])
            move(twins[0][1], "Neu/twin 2" + suffixes[0])
            delete(twins[1][0])
            move(twins[2][0], "Neu/twin 3" + suffixes[0])
            for i in range(5):
                write(f"Neu/new {i}{suffixes[i % 2]}")

            # Somebody changed two outputs: one byte, with the same size and time, and one more byte.
            changed = {output_name(names[1][10], ext), output_name(names[0][0], ext)}
            victim = out / output_name(names[1][10], ext)
            st = victim.stat()
            data = bytearray(victim.read_bytes())
            data[len(data) // 2] ^= 1
            victim.write_bytes(data)
            os.utime(victim, ns=(st.st_atime_ns, st.st_mtime_ns))
            with open(out / output_name(names[0][0], ext), "ab") as f:
                f.write(b"!")
            foreign = {"Album_Ü_ñ/CD_02/cover.jpg", "Кириллица/Треки/notes.txt", FOLDERS[3] + "/foreign" + ext, "Fremd/foreign" + ext}
            for name in foreign:
                (out / name).parent.mkdir(parents=True, exist_ok=True)
                (out / name).write_bytes(b"not written by takc: " + name.encode())

            want = oracle(before, after, ext, changed)
            sizes = tuple(len(x) for x in (want.moves, want.deleted, want.kept, want.converted, want.unchanged))
            check(sizes == (66, 62, 2, 18, 62), "the oracle has something of everything", str(sizes))
            old = tree(out)
            orphans = want.deleted | want.kept | set(want.moves.values())

            # Without --prune: named, and nothing else.
            plain = work / "plain"
            shutil.copytree(out, plain)
            state = snapshot(plain)
            dry = run(*options, "--dry-run", src, plain)
            check(dry.returncode == 0 and snapshot(plain) == state, "--dry-run writes nothing", dry.stderr[:300])
            r = run(*options, src, plain)
            for what, res in (("--dry-run", dry), ("the run", r)):
                got = lines_with("Source is gone: ", res.stdout)
                check(got == sorted(orphans), f"without --prune, {what} names the {len(orphans)} outputs whose source is gone", str(set(got) ^ orphans)[:300])
                check(f"Sources gone: {len(orphans)} " in res.stdout, f"and {what} counts them", res.stdout[-300:])
            got = tree(plain)
            check(
                r.returncode == 0 and all(got.get(o) == old[o] for o in orphans | foreign | want.unchanged) and set(got) == set(old) | want.converted | set(want.moves),
                "without --prune, every old output stays as it is",
                f"rc={r.returncode}, {r.stderr[:300]!r}",
            )

            # With --prune: first --dry-run, then the run.
            state = snapshot(out)
            dry = run(*options, "--prune", "--dry-run", src, out)
            check(snapshot(out) == state and dry.stdout.rstrip().endswith("Dry run: nothing was written."), "--prune --dry-run writes nothing")
            times = {o: (out / o).stat().st_mtime_ns for o in old}
            r = run(*options, "--prune", src, out)
            for what, res, verbs in (("--dry-run", dry, ("Would move: ", "Would delete: ", "Would keep: ")), ("the run", r, ("Moved: ", "Deleted: ", "Kept: "))):
                got_moves = dict(reversed(ln.split(" -> ")) for ln in lines_with(verbs[0], res.stdout))
                check(
                    res.returncode == 0
                    and set(got_moves) == set(want.moves)
                    and sorted(got_moves.values()) == sorted(want.moves.values())
                    and lines_with(verbs[1], res.stdout) == sorted(want.deleted)
                    and lines_with(verbs[2], res.stdout) == sorted(want.kept)
                    and prune_summary(res.stdout) == sizes[:3],
                    f"--prune: {what} names {sizes[0]} moves, {sizes[1]} deletions, and {sizes[2]} kept outputs",
                    f"rc={res.returncode}, {prune_summary(res.stdout)}, {res.stderr[:300]!r}",
                )
            check(parse_summary(r.stdout)[:4] == (len(after), sizes[3], len(after) - sizes[3], 0), f"{sizes[3]} files are converted, the moved ones are not", r.stdout[-300:])
            got = tree(out)
            check(set(got) == want.unchanged | want.converted | set(want.moves) | want.kept | foreign, "exactly the outputs of the oracle are there", str(set(got) ^ (want.unchanged | want.converted | set(want.moves) | want.kept | foreign))[:400])
            wrong = [o for o in want.unchanged | want.kept | foreign if got.get(o) != old[o] or (out / o).stat().st_mtime_ns != times[o]]
            wrong += [n for n, o in want.moves.items() if got.get(n) != old[o]]
            check(not wrong, "moved, kept, and foreign files are the same bytes as before", str(wrong[:3]))
            check(all(any(d.iterdir()) for d in out.rglob("*") if d.is_dir()), "no empty folder is left")
            check(recorded(out) == {record_key(o) for o in set(got) - foreign}, "the record names what is there, and nothing else")
            audio = audio_of(out, scratch) if ext == ".flac" else {}
            if not audio:
                checked = work / "checked"
                shutil.copytree(out, checked)
                for o in foreign | changed:
                    (checked / o).unlink(missing_ok=True)
                audio = audio_of(checked, scratch)
            wrong = [s for s, a in after.items() if audio.get(s.rsplit(".", 1)[0]) != hashlib.md5(a).digest()]
            check(not wrong, f"each of the {len(after)} sources has an output with its audio", str(wrong[:3]))
            r = run(*options, "--prune", src, out)
            check(r.returncode == 0 and parse_summary(r.stdout)[1:4] == (0, len(after), 0) and prune_summary(r.stdout) == (0, 0, 2) and tree(out) == got, "one more run changes nothing", r.stdout[-300:])

        for ext, (title, suffixes, options) in directions.items():
            print(f"\n=== {title}: interrupted at every step ===")
            work = tmp / f"steps{ext}"
            src, first, scratch = work / "source", work / "first", work / "scratch"
            one, two = suffixes
            before = {n: pcm() for n in (f"A/moved{one}", f"A/renamed{two}", f"A/deleted{one}", f"B/deleted{two}", f"A/edited{one}", f"A/same{one}", f"A/changed{one}")}
            write_sources(src, before, scratch)
            r = run(*options, src, first)
            assert r.returncode == 0, r.stderr
            (first / f"A/changed{ext}").write_bytes(b"changed by somebody")
            (first / f"A/foreign{ext}").write_bytes(b"not written by takc")
            after = dict(before)
            for old_name, new_name in ((f"A/moved{one}", f"C/D/moved{one}"), (f"A/renamed{two}", f"A/another name{two}")):
                (src / new_name).parent.mkdir(parents=True, exist_ok=True)
                (src / old_name).rename(src / new_name)
                after[new_name] = after.pop(old_name)
            for name in (f"A/deleted{one}", f"B/deleted{two}", f"A/changed{one}"):
                (src / name).unlink()
                del after[name]
            (src / "B").rmdir()
            for name in (f"A/edited{one}", f"A/new{two}"):
                after[name] = pcm()
                write_source(src / name, after[name])
            old = tree(first)
            whole = work / "whole"
            shutil.copytree(first, whole)
            r = run(*options, "--prune", src, whole)
            want = oracle(before, after, ext, {f"A/changed{ext}"})
            final = tree(whole)
            check(
                r.returncode == 0
                and prune_summary(r.stdout) == (2, 2, 1)
                and len(want.converted) == 2
                and set(final) == want.unchanged | want.converted | set(want.moves) | want.kept | {f"A/foreign{ext}"},
                "without an interruption: 2 converted, 2 moved, 2 deleted, 1 kept",
                f"rc={r.returncode}, {r.stdout[-200:]!r}, {r.stderr[:300]!r}",
            )

            def safe(files: dict[str, bytes]) -> bool:
                """No file is lost that still has a source, or that takc did not write."""
                return (
                    all(files.get(o) == old[o] for o in want.unchanged | want.kept | {f"A/foreign{ext}"})
                    and all(old[o] in (files.get(n), files.get(o)) for n, o in want.moves.items())
                    and all(files.get(o) in (old.get(o), final[o]) for o in want.converted)
                )

            for action in ("kill", "interrupt"):
                steps, problems = 0, []
                while True:
                    out = work / "out"
                    shutil.rmtree(out, ignore_errors=True)
                    shutil.copytree(first, out)
                    r = run(*options, "--prune", src, out, stop=f"{action}:{steps + 1}")
                    if r.returncode == 0:
                        break
                    steps += 1
                    left = {n: d for n, d in tree(out).items() if ".takc_tmp_" not in n}
                    if r.returncode != (STOPPED if action == "kill" else 1) or not safe(left) or (action == "interrupt" and len(left) != len(tree(out))):
                        problems.append(f"step {steps}: rc={r.returncode}, {sorted(left)}, {r.stderr[:200]!r}")
                    r = run(*options, "--prune", src, out)
                    left = {n: d for n, d in tree(out).items() if ".takc_tmp_" not in n}
                    if r.returncode != 0 or left != final or recorded(out) != {record_key(o) for o in set(final) - {f"A/foreign{ext}"}}:
                        problems.append(f"after step {steps}: rc={r.returncode}, {sorted(set(left) ^ set(final))}, {r.stderr[:200]!r}")
                    if steps > 200:
                        break
                check(20 < steps < 100 and not problems, f"{action} at each of {steps} steps loses nothing, and the next run ends as without it", str(problems[:3]))

        encode, decode = directions[".takx"][2], directions[".flac"][2]
        cases = [0]

        def small(files: dict[str, bytes], ext: str = ".takx") -> tuple[Path, Path]:
            """A converted folder of a few files."""
            cases[0] += 1
            src, out = tmp / f"case{cases[0]}" / "in", tmp / f"case{cases[0]}" / "out"
            write_sources(src, files, tmp / "scratch")
            r = run(*directions[ext][2], "-q", src, out)
            assert r.returncode == 0, r.stderr
            return src, out

        def refuses(src: Path, out: Path, label: str, reason: str, *args: object) -> None:
            """The run fails, says why, and changes no output."""
            before = snapshot(out)
            r = run(*(args or encode), "--prune", src, out)
            now = {n: v for n, v in snapshot(out).items() if n != RECORD}
            before.pop(RECORD, None)
            check(r.returncode == 1 and reason in r.stderr and now == before, label, f"rc={r.returncode}, {r.stderr[:300]!r}")

        def link(target: Path, name: Path) -> bool:
            """A link to a folder; on Windows a junction, which needs no privilege."""
            if os.name == "nt":
                return subprocess.run(["cmd", "/c", "mklink", "/J", str(name), str(target)], capture_output=True).returncode == 0
            name.symlink_to(target, target_is_directory=True)
            return True

        def forbid(path: Path) -> bool:
            """Makes a file or folder unreadable; False when this user can read it all the same."""
            if os.name == "nt":
                subprocess.run(["icacls", str(path), "/deny", "*S-1-1-0:(RD)"], capture_output=True, check=True)
            else:
                path.chmod(0)
            try:
                path.read_bytes() if path.is_file() else list(path.iterdir())
            except OSError:
                return True
            allow(path)
            return False

        def allow(path: Path) -> None:
            if os.name == "nt":
                subprocess.run(["icacls", str(path), "/remove:d", "*S-1-1-0"], capture_output=True, check=True)
            else:
                path.chmod(0o755)

        print("\n=== A source folder that is empty, missing, or partly unreadable ===")
        src, out = small({"A/1.wav": pcm(), "A/2.wav": pcm(), "B/3.wav": pcm()})
        aside = src.with_name("aside")
        src.rename(aside)
        refuses(src, out, "a missing input folder deletes nothing", "needs an existing folder")
        src.mkdir()
        refuses(src, out, "an empty input folder deletes nothing", "no supported audio file found")
        (src / "A").mkdir()
        (src / "A/readme.txt").write_text("no audio")
        refuses(src, out, "an input folder without audio deletes nothing", "no supported audio file found")
        shutil.rmtree(src)
        aside.rename(src)
        (src / "A/1.wav").unlink()
        if forbid(src / "B"):
            refuses(src, out, "a folder that cannot be listed: nothing is deleted anywhere", "could not be read completely")
            allow(src / "B")
        else:
            print("  [SKIP] this user can read every folder")
        aside.mkdir()
        (src / "B/3.wav").rename(aside / "3.wav")
        r = run(*encode, "--prune=all", src, out)
        check(
            r.returncode == 0 and set(tree(out)) == {"A/2.takx", "B/3.takx"} and prune_summary(r.stdout) == (0, 1, 1) and "is empty" in r.stdout,
            "a folder that is empty now may be a missing drive: its outputs are kept",
            f"rc={r.returncode}, {r.stdout[-300:]!r}",
        )
        (src / "B").rmdir()
        r = run(*encode, "--prune=all", src, out)
        check(r.returncode == 0 and set(tree(out)) == {"A/2.takx"} and not (out / "B").exists(), "without the empty folder they are deleted", r.stdout[-300:])

        src, out = small({"1.wav": pcm(), "2.wav": pcm(), "3.wav": pcm(), "4.wav": pcm()})
        whole = tree(out)
        (src / "1.wav").unlink()
        (src / "1.wav").mkdir()
        dangling = os.name != "nt"
        if dangling:
            (src / "2.wav").unlink()
            (src / "2.wav").symlink_to(tmp / "nowhere")
        unreadable = forbid(src / "3.wav")
        r = run(*encode, "--prune", src, out)
        if unreadable:
            allow(src / "3.wav")
        check(tree(out) == whole and "Deleted: " not in r.stdout, "a folder, a dead link, or an unreadable file with the name of the source: not gone", f"rc={r.returncode}, {r.stdout[-300:]!r}, {r.stderr[:300]!r}")

        print("\n=== The record ===")
        src, out = small({"1.wav": pcm(), "2.wav": pcm(), "3.wav": pcm()})
        (src / "1.wav").unlink()
        record = (out / RECORD).read_bytes()
        whole = tree(out)
        header, *lines = record.splitlines(keepends=True)
        (out / RECORD).unlink()
        r = run(*encode, "--prune", src, out)
        check(tree(out) == whole and "Deleted: " not in r.stdout, "without a record, nothing is deleted", r.stdout[-300:])
        wrong = []
        torn = [record[:-1], record[:-20], record[: -len(lines[-1]) + 5], record[: -len(lines[-1]) - 3], b"", record[:10]]
        for i, bad in enumerate([*torn, record.replace(lines[0], b"\x00" * len(lines[0])), record.replace(header, b"TAKC_FOLDER_STATE 4 1 1\n")]):
            (out / RECORD).write_bytes(bad)
            r = run(*encode, "--prune", src, out)
            if r.returncode != 1 or tree(out) != whole or "the record" not in r.stderr or "Deleted: " in r.stdout:
                wrong.append(f"{i}: rc={r.returncode}, {r.stdout[-200:]!r}, {r.stderr[:200]!r}")
        check(not wrong, "with a torn, damaged, or older record, nothing is deleted, and the exit code is 1", str(wrong[:3]))
        (out / RECORD).write_bytes(record[:-20])
        run(*encode, src, out)
        r = run(*encode, "--prune", src, out)
        check("the record" not in r.stderr and "1.takx" not in tree(out), "a torn end is repaired by the next run", f"{r.stdout[-300:]!r}, {r.stderr[:300]!r}")

        for label, spoil in (
            ("another MD5 of the output", lambda f: f[:10] + [("0" * 32 if f[10] != "0" * 32 else "1" * 32)] + f[11:]),
            ("a name outside the output folder", lambda f: [("../" + "x.takx").encode().hex()] + f[1:]),
            ("the name of another output", lambda f: [b"2.takx".hex()] + f[1:]),
        ):
            src, out = small({"1.wav": pcm(), "2.wav": pcm()})
            (out.parent / "x.takx").write_bytes(b"outside")
            (src / "1.wav").unlink()
            fields = [ln.split("\t") for ln in (out / RECORD).read_text(encoding="utf-8").splitlines()]
            fields = [spoil(f) if len(f) == 12 and bytes.fromhex(f[0]) == b"1.takx" else f for f in fields]
            (out / RECORD).write_text("".join("\t".join(f) + "\n" for f in fields), encoding="utf-8", newline="\n")
            whole = tree(out.parent)
            r = run(*encode, "--prune", src, out)
            check(tree(out.parent) == whole and "Deleted: " not in r.stdout, f"a line with {label}: nothing is deleted", f"{r.stdout[-300:]!r}, {r.stderr[:300]!r}")

        for ext in (".takx", ".flac"):
            sources = {n + directions[ext][1][0]: pcm() for n in ("gone", "stays", "moved")}
            src, out = small(sources, ext)
            gone, moved = (src / f"{n}{directions[ext][1][0]}" for n in ("gone", "moved"))
            gone.unlink()
            moved.rename(moved.with_name("new" + moved.suffix))
            kept_lines = [ln for ln in (out / RECORD).read_text(encoding="utf-8").splitlines(keepends=True) if ln.count("\t") != 11]
            (out / RECORD).write_text("".join(kept_lines), encoding="utf-8", newline="\n")
            r = run(*directions[ext][2], "--prune", src, out)
            check(
                r.returncode == 0 and set(tree(out)) == {n + ext for n in ("gone", "stays", "moved", "new")} and prune_summary(r.stdout) == (0, 0, 2) and "older version" in r.stdout,
                f"outputs that takc 2.14.0 recorded ({ext}) are named and kept",
                f"rc={r.returncode}, {r.stdout[-300:]!r}, {r.stderr[:200]!r}",
            )

        src, out = small({f"A/{i}.wav": pcm() for i in range(4)})
        shutil.rmtree(src / "A")
        for i in range(9):
            write_source(src / f"B/{i}.wav", pcm())
        write_source(src / "A/0.wav", pcm())
        whole = tree(out)
        for options in (["--dry-run"], []):
            r = run(*encode, "--prune", *options, src, out)
            check(r.returncode == 1 and "3 of the 4 recorded sources are gone" in r.stderr and all(o in tree(out) for o in whole), f"another drive with the same path: most sources are gone, nothing is deleted {options}", f"rc={r.returncode}, {r.stderr[:300]!r}")
        r = run(*encode, "--prune=all", src, out)
        check(r.returncode == 0 and prune_summary(r.stdout) == (0, 3, 0) and len(tree(out)) == 10, "--prune=all deletes them", f"rc={r.returncode}, {r.stdout[-300:]!r}")

        src, out = small({"1.wav": pcm(), "2.wav": pcm()})
        other = src.with_name("other")
        write_source(other / "9.wav", pcm())
        r = run(*encode, "--prune", other, out)
        check(r.returncode == 0 and set(tree(out)) == {"1.takx", "2.takx", "9.takx"} and "Source is gone" not in r.stdout, "outputs of another input folder are left alone", r.stdout[-300:])
        (src / "1.wav").unlink()
        moved = src.with_name("moved")
        src.rename(moved)
        r = run(*encode, "--prune", moved, out)
        check(r.returncode == 0 and set(tree(out)) == {"1.takx", "2.takx", "9.takx"}, "nothing is deleted when the input folder has another path", r.stdout[-300:])

        print("\n=== Links, read-only files, and one folder for both ===")
        src, out = small({"A/1.wav": pcm(), "A/2.wav": pcm(), "3.wav": pcm(), "4.wav": pcm(), "5.wav": pcm()})
        for n in ("A/1", "3", "4"):
            (src / f"{n}.wav").unlink()
        elsewhere = out.with_name("elsewhere")
        (out / "A").rename(elsewhere)
        assert link(elsewhere, out / "A")
        (out / "3.takx").chmod(0o444)
        expected = {"3.takx", "5.takx"}
        if os.name != "nt":
            (out / "4.takx").rename(elsewhere / "4.takx")
            (out / "4.takx").symlink_to(elsewhere / "4.takx")
            expected.add("4.takx")
        whole = tree(elsewhere)
        r = run(*encode, "--prune=all", src, out)
        (out / "3.takx").chmod(0o644)
        check(
            r.returncode == 0 and tree(elsewhere) == whole and {n for n in tree(out) if not n.startswith("A/")} == expected and prune_summary(r.stdout) == (0, 3 - len(expected), len(expected)),
            "an output behind a link and a read-only output are kept, also outside the output folder",
            f"rc={r.returncode}, {r.stdout[-400:]!r}, {r.stderr[:200]!r}",
        )
        check("through a link" in r.stdout and "read-only" in r.stdout, "and the run says why", r.stdout[-400:])

        src, out = small({"1.wav": pcm(), "2.wav": pcm()})
        shutil.copytree(out, src, dirs_exist_ok=True)  # as if converted there
        r = run(*encode, "-overwrite", src)
        assert r.returncode == 0, r.stderr
        (src / "1.wav").unlink()
        whole = tree(src)
        refused = "needs an output folder that is not the input folder"
        for label, args in (("the output folder is the input folder", [src]), ("it is the input folder by another name", [src, src.parent / "same"])):
            if len(args) == 2:
                assert link(src, args[1])
            r = run(*encode, "--prune", *args)
            check(r.returncode == 1 and refused in r.stderr and tree(src) == whole, f"refused: {label}", f"rc={r.returncode}, {r.stderr[:300]!r}")
        r = run(*encode, src)
        check(r.returncode == 0 and "Sources gone: 1 " in r.stdout and "Source is gone" not in r.stdout, "without --prune, one folder for both gives a number and no names", r.stdout[-300:])
        music = tmp / "nested" / "music"
        write_sources(music, {"1.wav": pcm(), "2.wav": pcm(), "music/3.wav": pcm()}, tmp / "scratch")
        r = run(*encode, music, music.parent)  # the input folder is inside the output folder
        assert r.returncode == 0, r.stderr
        (music / "1.wav").unlink()
        (music / "music/3.wav").unlink()
        whole = tree(music.parent)
        r = run(*decode, "--prune=all", music, music.parent)  # music/3.takx is a source now
        check(
            r.returncode == 0 and set(tree(music.parent)) == set(whole) - {"1.takx"} | {"3.flac"} and "music/3.takx" in whole and prune_summary(r.stdout) == (0, 1, 1),
            "an output that is also a file of the input folder is kept",
            f"rc={r.returncode}, {sorted(tree(music.parent))}, {r.stdout[-300:]!r}",
        )

        print("\n=== Names ===")
        src, out = small({"song.wav": pcm(), "other.wav": pcm()})
        old = (out / "song.takx").read_bytes()
        (src / "song.wav").unlink()
        (src / "song.flac").write_bytes(b"fLaC but nothing behind it")
        r = run(*encode, "--prune", src, out)
        check(r.returncode == 1 and tree(out).get("song.takx") == old and prune_summary(r.stdout) == (0, 0, 0), "a new source has the name of the old one, and it fails: the old output stays", f"rc={r.returncode}, {r.stdout[-300:]!r}")
        write_source(src / "song.flac", pcm())
        r = run(*encode, "--prune", src, out)
        check(r.returncode == 0 and set(tree(out)) == {"song.takx", "other.takx"} and tree(out)["song.takx"] != old, "a good one replaces it", f"rc={r.returncode}, {r.stderr[:300]!r}")

        src, out = small({"Straße/Song É.wav": pcm(), "b.wav": pcm()})
        old = tree(out)["Straße/Song É.takx"]
        for label, name in (("case", "song é.wav"), ("Unicode form", unicodedata.normalize("NFD", "song é.wav"))):
            current = next(p for p in (src / "Straße").iterdir())
            current.rename(current.with_name(name))
            r = run(*encode, "--prune", src, out)
            check(r.returncode == 0 and parse_summary(r.stdout)[:4] == (2, 0, 2, 0) and sorted(tree(out).values()) == sorted([old, tree(out)["b.takx"]]), f"a new name that differs in {label} only: one output, not converted again", f"rc={r.returncode}, {r.stdout[-300:]!r}, {r.stderr[:300]!r}")
            r = run(*encode, "--prune", src, out)
            check(parse_summary(r.stdout)[:4] == (2, 0, 2, 0) and prune_summary(r.stdout) == (0, 0, 0), "and the next run finds everything in place", r.stdout[-300:])

        src, out = small({"a.wav": pcm(), "b.wav": pcm()})
        (src / "a.wav").rename(src / "c.wav")
        (out / "c.takx").write_bytes(b"not written by takc")
        r = run(*encode, "--prune", src, out)
        check(r.returncode == 1 and "is not tracked" in r.stderr and tree(out)["c.takx"] == b"not written by takc", "a moved output never replaces a file that takc did not write", f"rc={r.returncode}, {r.stderr[:300]!r}")
        (out / "c.takx").unlink()
        (out / "c.takxc").write_bytes(b"a correction file of something else")
        r = run(*encode, "--prune", src, out)
        check(r.returncode == 1 and "c.takx" not in tree(out), "nor is it put beside the correction file of another recording", f"rc={r.returncode}, {r.stderr[:300]!r}")

        src, out = small({"a.wav": pcm(), "b.wav": pcm(), "c.wav": pcm()})
        (src / "a.wav").unlink()
        (out / "a.takx").unlink()
        r = run(*encode, "--prune", src, out)
        check(r.returncode == 0 and prune_summary(r.stdout) == (0, 0, 0) and recorded(out) == {"b.takx", "c.takx"}, "an output that is gone too is forgotten", r.stdout[-300:])

        if os.name == "nt":
            src, out = small({"a.wav": pcm(), "b.wav": pcm()})
            deep = src / ("d" * 100) / ("e" * 100) / ("f" * 60)
            os.makedirs("\\\\?\\" + str(deep))
            with open("\\\\?\\" + str(deep / "long.wav"), "wb") as f:
                f.write((src / "b.wav").read_bytes())
            (src / "a.wav").unlink()
            whole = tree(out)
            r = run(*encode, "--prune", src, out)
            check(
                (r.returncode == 1 and set(tree(out)) == set(whole)) or (r.returncode == 0 and len(tree(out)) == 2),
                "a path that is too long for Windows is an error, and nothing is deleted",
                f"rc={r.returncode}, {r.stdout[-300:]!r}, {r.stderr[:300]!r}",
            )
            shutil.rmtree("\\\\?\\" + str(src / ("d" * 100)))

        print("\n=== Options, and correction files ===")
        src, out = small({"a.wav": pcm(), "b.wav": pcm()})
        (src / "a.wav").rename(src / "c.wav")
        whole = tree(out)
        r = run("-e", "-x", "-p1", "--prune", src, out)
        check(r.returncode == 0 and parse_summary(r.stdout)[:4] == (2, 2, 0, 0) and prune_summary(r.stdout) == (0, 1, 0) and set(tree(out)) == {"b.takx", "c.takx"}, "with other options a moved source is converted again", r.stdout[-300:])
        (src / "c.wav").rename(src / "d.wav")
        r = run("-e", "-x", "-p1", "--prune", "-overwrite", "-q", src, out)
        check(r.returncode == 0 and parse_summary(r.stdout)[:4] == (2, 2, 0, 0) and r.stdout.count("\n") == 4 and prune_summary(r.stdout) == (0, 1, 0) and set(tree(out)) == {"b.takx", "d.takx"}, "also with -overwrite; -q prints only the summary", r.stdout[-300:])

        src, out = tmp / "hybrid" / "in", tmp / "hybrid" / "out"
        src.mkdir(parents=True)
        for name in ("a", "b", "c"):
            write_wav_16s(tmp / "one.wav", pcm())
            r = run("-e", "-x", "-p0", "-lossy3", "-c", "-q", tmp / "one.wav", src / f"{name}.takx")
            assert r.returncode == 0 and (src / f"{name}.takxc").exists(), r.stderr
        r = run(*decode, src, out)
        assert r.returncode == 0, r.stderr
        old = tree(out)
        for name in ("a", "b"):
            (src / f"{name}.takx").rename(src / f"new_{name}.takx")
        (src / "a.takxc").rename(src / "new_a.takxc")
        r = run(*decode, "--prune", src, out)
        now = tree(out)
        check(
            r.returncode == 0 and set(now) == {"new_a.flac", "new_b.flac", "c.flac"} and now["new_a.flac"] == old["a.flac"] and now["new_b.flac"] != old["b.flac"] and prune_summary(r.stdout) == (1, 1, 0),
            "an output is moved only when the correction file moved too",
            f"rc={r.returncode}, {r.stdout[-300:]!r}, {r.stderr[:200]!r}",
        )
        correction = src / "c.takxc"
        times = correction.stat()
        data = bytearray(correction.read_bytes())
        data[len(data) // 2] ^= 0x55
        (src / "c.takx").rename(src / "new_c.takx")
        correction.unlink()
        correction = src / "new_c.takxc"
        correction.write_bytes(data)
        os.utime(correction, ns=(times.st_atime_ns, times.st_mtime_ns))
        r = run(*decode, "--prune", src, out)
        check(
            r.returncode == 1 and "new_c.flac" not in tree(out) and tree(out)["c.flac"] == old["c.flac"] and prune_summary(r.stdout) == (0, 0, 1) and "Error [new_c.takx]" in r.stderr,
            "nor when other bytes are in a correction file of the same size and time: that source fails, and the output of its old name is kept",
            f"rc={r.returncode}, {r.stdout[-300:]!r}, {r.stderr[:200]!r}",
        )

        src, out = small({"a.wav": pcm(), "b.wav": pcm(), "c.wav": pcm(), "e.wav": pcm()})
        (src / "a.wav").rename(src / "d.wav")
        (src / "b.wav").unlink()
        (out / "d.takx").write_bytes(b"not from takc")
        whole = tree(out)
        for options in (["--dry-run"], []):
            r = run(*encode, "--prune", *options, src, out)
            left = dict(whole) if options else {n: d for n, d in whole.items() if n != "b.takx"}
            check(r.returncode == 1 and prune_summary(r.stdout) == (0, 1, 1) and tree(out) == left, f"a renamed source whose new output name is taken fails, and its old output is kept {options}", f"rc={r.returncode}, {r.stdout[-300:]!r}, {sorted(tree(out))}")

        src, out = small({"a.wav": pcm(), "b.wav": pcm(), "c.wav": pcm(), "d.wav": pcm()})
        (src / "a.wav").rename(src / "e.wav")
        (src / "b.wav").unlink()
        if forbid(src / "e.wav"):
            whole = tree(out)
            r = run(*encode, "--prune", src, out)
            allow(src / "e.wav")
            check(r.returncode == 1 and prune_summary(r.stdout) == (0, 0, 2) and tree(out) == whole, "a new source that cannot be read may be any that is gone: outputs of sources of its size are kept", f"rc={r.returncode}, {r.stdout[-300:]!r}, {sorted(tree(out))}")
            r = run(*encode, "--prune", src, out)
            check(r.returncode == 0 and prune_summary(r.stdout) == (1, 1, 0) and set(tree(out)) == {"c.takx", "d.takx", "e.takx"}, "once it can be read, its output is moved, and the other one deleted", f"rc={r.returncode}, {r.stdout[-300:]!r}, {sorted(tree(out))}")
        else:
            print("  [SKIP] this user can read every file")

        src, out = small({"a.wav": pcm()})
        whole = tree(out)
        for args in (["-e", "--prune", src / "a.wav", tmp / "x.takx"], ["--verify", "--prune", out], ["-t", "--prune", out], ["-d", "--prune", out / "a.takx", tmp / "x.wav"]):
            r = run(*args)
            check(r.returncode == 1 and "--prune" in r.stderr and tree(out) == whole, f"refused: {args[0]} --prune {Path(args[-1]).name}", f"rc={r.returncode}, {r.stderr[:300]!r}")

        print("\n=== Changes during the run ===")

        def meanwhile(src: Path, out: Path, change: object, point: str = "delete") -> subprocess.CompletedProcess[str]:
            """Runs `change` when takc reaches `point`: by default, right before it looks at the first output to delete."""
            go = tmp / "go"
            reached = tmp / "go.reached"
            for f in (go, reached):
                f.unlink(missing_ok=True)
            env = {**os.environ, "TAKC_TEST_STOP": f"wait:{point}:{go}"}
            with subprocess.Popen([takc, *encode, "--prune", str(src), str(out)], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8", errors="replace", env=env) as proc:
                limit = time.monotonic() + 60
                while not reached.exists() and proc.poll() is None and time.monotonic() < limit:
                    time.sleep(0.01)
                assert reached.exists(), proc.communicate()
                change()  # type: ignore[operator]
                go.write_bytes(b"")
                stdout, stderr = proc.communicate(timeout=60)
            return subprocess.CompletedProcess([], proc.returncode, stdout, stderr)

        src, out = small({"1.wav": pcm(), "2.wav": pcm()})
        full = record_lines(out)
        for i in (1, 2):
            write_source(src / f"{i}.wav", pcm())
        r = meanwhile(src, out, lambda: write_source(src / "1.wav", pcm()), "begin")
        lines = record_lines(out)
        check(
            r.returncode == 0 and len(full) == 4 and len(lines) == 3 and sorted(len(line) for line in lines) == [9, 9, 12],
            "a source that changes while it is converted is recorded without checksums",
            f"rc={r.returncode}, {lines}",
        )

        files = {"A/1.wav": pcm(), "A/2.wav": pcm(), "B/3.wav": pcm(), "B/4.wav": pcm()}
        for label, change, code, left in (
            ("the input folder disappears: nothing is deleted", lambda: src.rename(src.with_name("unplugged")), 1, {"A/1", "A/2", "B/3", "B/4"}),
            ("the input folder is another one now: nothing is deleted", lambda: (src.rename(src.with_name("unplugged")), shutil.copytree(src.with_name("unplugged"), src)), 1, {"A/1", "A/2", "B/3", "B/4"}),
            ("a folder is empty now: its outputs are kept", lambda: [(src / "B" / f"{n}.wav").unlink(missing_ok=True) for n in (3, 4)], 0, {"A/2", "B/3", "B/4"}),
            ("a source is back: its output is kept", lambda: write_source(src / "A/1.wav", pcm()), 0, {"A/1", "A/2", "B/4"}),
            ("an output is changed: it is kept", lambda: (out / "A/1.takx").write_bytes(b"changed"), 0, {"A/1", "A/2", "B/4"}),
        ):
            src, out = small(files)
            (src / "A/1.wav").unlink()
            (src / "B/3.wav").unlink()
            r = meanwhile(src, out, change)
            check(r.returncode == code and set(tree(out)) == {f"{n}.takx" for n in left}, label, f"rc={r.returncode}, {sorted(tree(out))}, {r.stdout[-300:]!r}, {r.stderr[:200]!r}")

    print(f"\nSummary: {counts['passed']} passed, {counts['failed']} failed")
    return 0 if counts["failed"] == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
