#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Verifies tools/takx_tag rewrites tags without altering any audio frame bytes or PCM."""

from __future__ import annotations

import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_cover_art_and_tags import (  # noqa: E402
    build_picture_block,
    make_minimal_jpeg,
    make_minimal_png,
    make_pcm16_stereo,
    write_flac_with_metadata,
)
from test_flac_cuesheet import extract_flac_blocks  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
K_HEADER_SIZE = 34
K_FOOTER_SIZE = 49
K_CHUNK_TAGS = 0x03
K_CHUNK_AUDIO_FRAME = 0x10
K_CHUNK_FOOTER = 0xFF


def parse_tkx2_audio_and_footer(raw: bytes) -> tuple[list[bytes], dict[str, object]]:
    assert raw[:4] == b"TKX2", "bad TKX2 magic"
    off = K_HEADER_SIZE
    audio_chunks: list[bytes] = []
    while off < len(raw):
        ctype = raw[off]
        if ctype == K_CHUNK_FOOTER:
            assert off + K_FOOTER_SIZE == len(raw), "trailing bytes after footer"
            assert raw[off + 45 : off + 49] == b"2XKT", "bad footer magic"
            total_samples, total_frames, seek_off = struct.unpack_from("<QQQ", raw, off + 1)
            md5 = raw[off + 25 : off + 41]
            return audio_chunks, {
                "flags": raw[5],
                "total_samples": total_samples,
                "total_frames": total_frames,
                "seek_off": seek_off,
                "md5": md5,
            }
        plen = struct.unpack_from("<Q", raw, off + 1)[0]
        chunk_end = off + 9 + plen + 4
        assert chunk_end <= len(raw), "truncated chunk"
        if ctype == K_CHUNK_AUDIO_FRAME:
            audio_chunks.append(raw[off:chunk_end])
        off = chunk_end
    raise AssertionError("missing footer")


def read_tags_chunk(raw: bytes) -> dict[bytes, bytes]:
    """The tags as they are stored, read without the program under test."""
    off = K_HEADER_SIZE
    while raw[off] != K_CHUNK_FOOTER:
        plen = struct.unpack_from("<Q", raw, off + 1)[0]
        if raw[off] == K_CHUNK_TAGS:
            p = raw[off + 9 : off + 9 + plen]
            tags: dict[bytes, bytes] = {}
            pos = 4
            for _ in range(struct.unpack_from("<I", p, 0)[0]):
                klen, vlen = struct.unpack_from("<II", p, pos)
                pos += 8
                tags[p[pos : pos + klen]] = p[pos + klen : pos + klen + vlen]
                pos += klen + vlen
            assert pos == len(p), "trailing bytes in the tags chunk"
            return tags
        off += 9 + plen + 4
    return {}


def run_cmd(cmd: list[str], expect_ok: bool = True) -> subprocess.CompletedProcess[str]:
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, errors="replace")
    if expect_ok and r.returncode != 0:
        raise AssertionError(f"Command failed ({r.returncode}): {cmd}\nstdout:\n{r.stdout}\nstderr:\n{r.stderr}")
    if not expect_ok and r.returncode == 0:
        raise AssertionError(f"Command unexpectedly passed: {cmd}\nstdout:\n{r.stdout}")
    return r


def main() -> int:
    takc = os.environ.get("TAKC_BIN")
    tag_bin = os.environ.get("TAKX_TAG_BIN")
    if not takc or not Path(takc).is_file():
        print(f"ERROR: TAKC_BIN missing: {takc!r}", file=sys.stderr)
        return 2
    if not tag_bin or not Path(tag_bin).is_file():
        print(f"ERROR: TAKX_TAG_BIN missing: {tag_bin!r}", file=sys.stderr)
        return 2

    wav = ROOT / "tests" / "fixtures" / "wavs" / "my_s16_44_st.wav"
    assert wav.is_file(), f"Missing fixture {wav}"
    passed = 0

    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        orig = tmp / "orig.takx"
        run_cmd([takc, "-e", "-x", "-p0", "-overwrite", str(wav), str(orig)])
        orig_bytes = orig.read_bytes()
        orig_audio, orig_meta = parse_tkx2_audio_and_footer(orig_bytes)
        assert orig_audio, "Expected >= 1 audio frame"
        assert (int(orig_meta["flags"]) & 0x10) == 0, "Expected no tags initially"

        # 1. Read empty tags
        r = run_cmd([tag_bin, str(orig)])
        assert r.stdout == "", repr(r.stdout)
        passed += 1

        # 2. Byte-identical no-op rewrite
        copy_p = tmp / "copy.takx"
        run_cmd([tag_bin, "-o", str(copy_p), str(orig)])
        assert copy_p.read_bytes() == orig_bytes, "No-op rewrite altered bytes"
        passed += 1

        # 3. Add tags to separate output; prove audio frames + MD5 + seekable decode unchanged
        tagged = tmp / "tagged.takx"
        run_cmd(
            [
                tag_bin,
                "-o",
                str(tagged),
                "--set",
                "TITLE=Lossless Test",
                "--set",
                "NOTE=contains=equals",
                "--set",
                "ARTIST=TAK-X",
                str(orig),
            ]
        )
        t_audio, t_meta = parse_tkx2_audio_and_footer(tagged.read_bytes())
        assert t_audio == orig_audio, "Audio frame bytes changed when adding tags!"
        assert t_meta["total_samples"] == orig_meta["total_samples"]
        assert t_meta["total_frames"] == orig_meta["total_frames"]
        assert t_meta["md5"] == orig_meta["md5"]
        assert (int(t_meta["flags"]) & 0x10) != 0, "kFlagHasTags not set"
        if orig_meta["seek_off"]:
            assert int(t_meta["seek_off"]) > int(orig_meta["seek_off"]), "seek_off did not shift for inserted tags"
        r_list = run_cmd([tag_bin, str(tagged)])
        assert r_list.stdout.splitlines() == [
            "ARTIST=TAK-X",
            "NOTE=contains=equals",
            "TITLE=Lossless Test",
        ], r_list.stdout
        r_get = run_cmd([tag_bin, "--get", "NOTE", str(tagged)])
        assert r_get.stdout.strip() == "contains=equals"
        run_cmd([takc, "-t", str(tagged)])
        dec_wav = tmp / "dec.wav"
        run_cmd([takc, "-d", "-overwrite", str(tagged), str(dec_wav)])
        assert dec_wav.read_bytes() == wav.read_bytes(), "Decoded WAV differs after adding tags"
        passed += 1

        # 4. In-place edit (update + remove)
        run_cmd([tag_bin, "-i", "--set", "TITLE=Renamed", "--remove", "ARTIST", str(tagged)])
        e_audio, e_meta = parse_tkx2_audio_and_footer(tagged.read_bytes())
        assert e_audio == orig_audio, "Audio frame bytes changed on in-place edit!"
        assert e_meta["md5"] == orig_meta["md5"]
        r_list2 = run_cmd([tag_bin, str(tagged)])
        assert r_list2.stdout.splitlines() == ["NOTE=contains=equals", "TITLE=Renamed"], r_list2.stdout
        run_cmd([takc, "-t", str(tagged)])
        passed += 1

        # 5. Clear all tags in place -> exact byte match with original untagged stream
        run_cmd([tag_bin, "--clear", str(tagged)])
        assert tagged.read_bytes() == orig_bytes, "Clearing tags did not restore exact untagged bytes"
        run_cmd([tag_bin, "--get", "TITLE", str(tagged)], expect_ok=False)
        passed += 1

        # 6. Multi-frame conformance vector with seek check after tag rewrite
        mf_vec = ROOT / "tests" / "conformance" / "vectors" / "feat_decorr_1_5_6_7_postfir.takx"
        mf_orig = mf_vec.read_bytes()
        mf_audio, mf_meta = parse_tkx2_audio_and_footer(mf_orig)
        mf_out = tmp / "mf_tagged.takx"
        run_cmd([tag_bin, "-o", str(mf_out), "--set", "ALBUM=Conformance", str(mf_vec)])
        mf_out_audio, mf_out_meta = parse_tkx2_audio_and_footer(mf_out.read_bytes())
        assert mf_out_audio == mf_audio, "Audio frame bytes changed on conformance vector!"
        assert mf_out_meta["md5"] == mf_meta["md5"]
        run_cmd([takc, "-t", str(mf_out)])
        passed += 1

        # 7. Corrupt audio frame CRC is rejected
        bad = bytearray(orig_bytes)
        bad[K_HEADER_SIZE + 12] ^= 0xFF
        bad_p = tmp / "bad.takx"
        bad_p.write_bytes(bytes(bad))
        run_cmd([tag_bin, "-o", str(tmp / "bad_out.takx"), "--set", "K=V", str(bad_p)], expect_ok=False)
        passed += 1

        # 8. Invalid --set syntax rejected
        run_cmd([tag_bin, "-o", str(tmp / "x.takx"), "--set", "=noval", str(orig)], expect_ok=False)
        passed += 1

        # 9-11. Data after the end of the stream would be lost, so the tags are not changed
        for tail in (mf_orig, b"some junk", b"TAG" + bytes(125)):
            longer = tmp / "longer.takx"
            longer.write_bytes(orig_bytes + tail)
            files = sorted(p.name for p in tmp.iterdir())
            for args in (["-i", "--set", "K=V"], ["--clear"], ["-o", str(tmp / "none.takx"), "--set", "K=V"]):
                r = run_cmd([tag_bin, *args, str(longer)], expect_ok=False)
                assert f"{len(tail)} byte(s)" in r.stderr, r.stderr
            assert longer.read_bytes() == orig_bytes + tail, "The refused file was changed"
            assert sorted(p.name for p in tmp.iterdir()) == files, "A refused edit left a file behind"
            passed += 1

        # 12-16. Tags with several values: three artists, two pictures, and a text of 100 lines
        artists = ["Ann \u00c5ngstr\u00f6m", "Ben", "Chlo\u00e9"]
        lyrics = "\n".join(f"Line {i} \u2014 text = more" for i in range(100))
        pictures = [
            build_picture_block(3, "image/png", "Front", 2, 2, 24, 0, make_minimal_png()),
            build_picture_block(4, "image/jpeg", "Back", 1, 1, 24, 0, make_minimal_jpeg()),
        ]
        flac = tmp / "many.flac"
        write_flac_with_metadata(
            flac,
            make_pcm16_stereo(),
            [("TITLE", "Old"), *(("ARTIST", a) for a in artists), ("LYRICS", lyrics), ("DATE", "1999")],
            pictures,
        )
        many = tmp / "many.takx"
        run_cmd([takc, "-e", "-x", "-p0", "-overwrite", str(flac), str(many)])
        before = read_tags_chunk(many.read_bytes())
        many_audio, _ = parse_tkx2_audio_and_footer(many.read_bytes())
        assert before[b"ARTIST"] == "\0".join(artists).encode(), before[b"ARTIST"]
        assert before[b"METADATA_BLOCK_PICTURE"].count(b"\0") == 1, "expected two pictures"
        assert before[b"LYRICS"].count(b"\n") == 99, "expected a text of 100 lines"
        passed += 1

        for edit, key, value in (
            (["--set", "TITLE=New"], b"TITLE", b"New"),
            (["--remove", "DATE"], b"DATE", None),
            (["--set", "ALBUM=Added"], b"ALBUM", b"Added"),
            (["--add", "ARTIST=Dana"], b"ARTIST", before[b"ARTIST"] + b"\0Dana"),
        ):
            edited = tmp / "edited.takx"
            edited.write_bytes(many.read_bytes())
            run_cmd([tag_bin, "-i", *edit, str(edited)])
            want = dict(before)
            if value is None:
                del want[key]
            else:
                want[key] = value
            assert read_tags_chunk(edited.read_bytes()) == want, f"{edit} changed another tag"
            assert parse_tkx2_audio_and_footer(edited.read_bytes())[0] == many_audio, "Audio frame bytes changed"
        passed += 1

        # A line for each value
        listed = subprocess.run([tag_bin, "--get", "ARTIST", str(edited)], stdout=subprocess.PIPE, check=True).stdout
        assert listed.decode("utf-8").splitlines() == [*artists, "Dana"], listed
        listed = subprocess.run([tag_bin, str(edited)], stdout=subprocess.PIPE, check=True).stdout
        assert b"\0" not in listed, "NUL in the list of tags"
        lines = listed.decode("utf-8").splitlines()
        assert [ln for ln in lines if ln.startswith("ARTIST=")] == [f"ARTIST={a}" for a in [*artists, "Dana"]], lines
        assert sum(ln.startswith("METADATA_BLOCK_PICTURE=") for ln in lines) == 2, "expected a line for each picture"
        passed += 1

        # Every value arrives in a FLAC file made from the edited one
        run_cmd([tag_bin, "-i", "--set", "TITLE=New", str(many)])
        back = tmp / "back.flac"
        run_cmd([takc, "-d", "-f=flac", "-overwrite", str(many), str(back)])
        comments, _, back_pictures = extract_flac_blocks(back)
        assert [v for k, v in comments if k.upper() == "ARTIST"] == artists, comments
        assert [v for k, v in comments if k.upper() == "LYRICS"] == [lyrics], "The text of 100 lines changed"
        assert [v for k, v in comments if k.upper() == "TITLE"] == ["New"], comments
        assert back_pictures == pictures, "The pictures changed"
        passed += 1

        # --set replaces all values of its key, and a refused --add changes nothing
        run_cmd([tag_bin, "-i", "--set", "ARTIST=Only", str(many)])
        assert read_tags_chunk(many.read_bytes())[b"ARTIST"] == b"Only"
        kept = many.read_bytes()
        run_cmd([tag_bin, "-i", "--add", "=novalue", str(many)], expect_ok=False)
        assert many.read_bytes() == kept, "A refused edit changed the file"
        passed += 1

    print(f"SUMMARY [takx_tag_suite]: PASS={passed}, FAIL=0, TOTAL={passed}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
