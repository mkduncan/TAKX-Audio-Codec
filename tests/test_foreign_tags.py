#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""End-to-end tests of the tags and pictures that takc takes from other formats than FLAC: they arrive in a .takx file and
in the .flac file made from that, with every value and every line, and what cannot be kept is named.

AIFF and WAV files need only the Python standard library. The other formats need FFmpeg (`--require-ffmpeg` fails without
it), and `--require-mutagen` fails without the independent reader and writer.
"""
from __future__ import annotations

import argparse
import base64
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

from test_cover_art_and_tags import make_minimal_jpeg
from test_flac_cuesheet import extract_flac_blocks
from test_folder_convert import make_minimal_png, make_pcm16_stereo, resolve_takc, write_aiff_16s, write_caf_16s, write_wav_16s

RATE = 44100
LYRICS = "\n".join(f"Line {i}: für Élise, ночь, 夜 𝄞" for i in range(20))
PNG = make_minimal_png(3, 2, 1)
JPEG = make_minimal_jpeg()
FRONT = (3, "image/png", "Vorne ♪", PNG)
BACK = (4, "image/jpeg", "", JPEG)
ARTISTS = ["One & Co", "Две", "三"]
Picture = "tuple[int, str, str, bytes]"

WANTED = {
    "TITLE": ["Ein Töner"],
    "ARTIST": ARTISTS,
    "ALBUM": ["Das Album"],
    "ALBUMARTIST": ["Alle"],
    "TRACKNUMBER": ["3"],
    "TRACKTOTAL": ["12"],
    "DISCNUMBER": ["1"],
    "DISCTOTAL": ["2"],
    "DATE": ["2024-05-17"],
    "GENRE": ["Jazz", "Own Genre"],
    "COMPOSER": ["Comp. Oser"],
    "COMMENT": ["first line\nsecond line"],
    "LYRICS": [LYRICS],
    "ISRC": ["DEAAA2400001"],
    "My Field": ["mine", "and mine"],
}


# ------------------------------------------------------------------------------------------------------ tag writers


def id3_text(encoding: int, text: str, end: bool = False) -> bytes:
    if encoding == 0:
        return text.encode("latin-1") + (b"\0" if end else b"")
    if encoding == 3:
        return text.encode("utf-8") + (b"\0" if end else b"")
    data = (b"\xff\xfe" + text.encode("utf-16-le")) if encoding == 1 else text.encode("utf-16-be")
    return data + (b"\0\0" if end else b"")


def id3_frame(version: int, name: str, body: bytes, flags: int = 0) -> bytes:
    if version == 2:
        return name.encode() + len(body).to_bytes(3, "big") + body
    size = synchsafe(len(body)) if version == 4 else struct.pack(">I", len(body))
    return name.encode() + size + struct.pack(">H", flags) + body


def synchsafe(n: int) -> bytes:
    return bytes((n >> shift) & 0x7F for shift in (21, 14, 7, 0))


def id3_tag(version: int, frames: bytes, flags: int = 0, padding: int = 100) -> bytes:
    body = frames + bytes(padding)
    if flags & 0x80 and version < 4:
        body = unsynchronise(body)
    return b"ID3" + bytes((version, 0, flags)) + synchsafe(len(body)) + body


def unsynchronise(data: bytes) -> bytes:
    return re.sub(rb"\xff(?=[\xe0-\xff\x00])", b"\xff\x00", data)


def wanted_id3(version: int, encoding: int, flags: int = 0, padding: int = 100) -> bytes:
    """The fields of WANTED and both pictures."""
    v22 = version == 2
    names = {"TIT2": "TT2", "TPE1": "TP1", "TALB": "TAL", "TPE2": "TP2", "TRCK": "TRK", "TPOS": "TPA", "TCON": "TCO", "TCOM": "TCM"}
    names |= {"COMM": "COM", "USLT": "ULT", "TSRC": "TRC", "TXXX": "TXX", "APIC": "PIC", "TYER": "TYE", "TDAT": "TDA"}

    def frame(name: str, *parts: object) -> bytes:
        body = bytes((encoding,)) + b"".join(p if isinstance(p, bytes) else id3_text(encoding, str(p), end=True) for p in parts[:-1])
        last = parts[-1]
        return id3_frame(version, names[name] if v22 else name, body + (last if isinstance(last, bytes) else id3_text(encoding, str(last))))

    out = frame("TIT2", WANTED["TITLE"][0]) + frame("TPE1", *ARTISTS) + frame("TALB", "Das Album") + frame("TPE2", "Alle")
    out += frame("TRCK", "3/12") + frame("TPOS", "1/2") + frame("TCOM", "Comp. Oser") + frame("TSRC", "DEAAA2400001")
    out += frame("TCON", "8", "Own Genre") if version == 4 else frame("TCON", "(8)Own Genre")
    out += frame("TDRC", "2024-05-17") if version == 4 else frame("TYER", "2024") + frame("TDAT", "1705")
    out += frame("COMM", b"deu", "", WANTED["COMMENT"][0]) + frame("USLT", b"eng", "", LYRICS)
    out += frame("TXXX", "My Field", "mine", "and mine")
    for kind, mime, text, data in (FRONT, BACK):
        out += frame("APIC", (b"PNG" if kind == 3 else b"JPG") if v22 else mime.encode() + b"\0", bytes((kind,)), text, data)
    return id3_tag(version, out, flags, padding)


def with_id3_footer(tag: bytes) -> bytes:
    """A tag of ID3v2.4 as it stands behind the audio: without padding, and with a copy of its header at its end."""
    flagged = tag[:5] + bytes((tag[5] | 0x10,)) + tag[6:]
    return flagged + b"3DI" + flagged[3:10]


def ape_item(key: str, value: bytes, kind: int = 0) -> bytes:
    return struct.pack("<II", len(value), kind << 1) + key.encode() + b"\0" + value


def ape_tag(items: list[bytes]) -> bytes:
    body = b"".join(items)

    def edge(is_header: bool) -> bytes:
        return b"APETAGEX" + struct.pack("<IIII", 2000, len(body) + 32, len(items), 0x80000000 | (0x20000000 if is_header else 0)) + bytes(8)

    return edge(True) + body + edge(False)


def wanted_ape() -> bytes:
    names = {"ALBUMARTIST": "Album Artist", "DATE": "Year"}
    items = [
        ape_item(names.get(key, key.title() if key.isupper() else key), "\0".join(values).encode())
        for key, values in WANTED.items()
        if key not in ("TRACKNUMBER", "TRACKTOTAL", "DISCNUMBER", "DISCTOTAL")
    ]
    items += [ape_item("Track", b"3/12"), ape_item("Disc", b"1/2")]
    items += [ape_item("Cover Art (Front)", b"cover.png\0" + PNG, 1), ape_item("Cover Art (Back)", b"back.jpg\0" + JPEG, 1)]
    return ape_tag(items)


def info_list(fields: list[tuple[str, bytes]]) -> bytes:
    body = b"INFO"
    for name, value in fields:
        body += name.encode() + struct.pack("<I", len(value)) + value + bytes(len(value) % 2)
    return b"LIST" + struct.pack("<I", len(body)) + body


def with_chunks(riff: bytes, before: bytes = b"", after: bytes = b"", order: str = "<") -> bytes:
    """A WAV or AIFF file with more chunks after its header and at its end."""
    data = riff[:12] + before + riff[12:] + after
    return data[:4] + struct.pack(order + "I", len(data) - 8) + data[8:]


def chunk(name: bytes, body: bytes, order: str = "<") -> bytes:
    return name + struct.pack(order + "I", len(body)) + body + bytes(len(body) % 2)


ASF_HEADER = bytes.fromhex("3026B2758E66CF11A6D900AA0062CE6C")
ASF_CONTENT = bytes.fromhex("3326B2758E66CF11A6D900AA0062CE6C")
ASF_FIELDS = bytes.fromhex("40A4D0D207E3D21197F000A0C95EA850")
ASF_EXTENSION = bytes.fromhex("B503BF5F2EA9CF118EE300C00C205365")
ASF_METADATA = bytes.fromhex("EACBF8C5AF5B77488467AA8C44FA4CCA")
ASF_LIBRARY = bytes.fromhex("941C23449894D149A1411D134E457054")
ASF_STREAM = bytes.fromhex("9107DCB7B7A9CF118EE600C00C205365")
ASF_AUDIO = bytes.fromhex("409E69F84D5BCF11A8FD00805F5C442B")
ASF_VIDEO = bytes.fromhex("C0EF19BC4D5BCF11A8FD00805F5C442B")
AsfField = "tuple[str, int, bytes]"


def asf_text(text: str) -> bytes:
    return text.encode("utf-16-le") + b"\0\0"


def asf_object(name: bytes, body: bytes) -> bytes:
    return name + struct.pack("<Q", 24 + len(body)) + body


def asf_content(*texts: str) -> bytes:
    values = [asf_text(t) if t else b"" for t in texts]
    return asf_object(ASF_CONTENT, struct.pack("<5H", *map(len, values)) + b"".join(values))


def asf_fields(fields: list[AsfField]) -> bytes:
    body = struct.pack("<H", len(fields))
    for name, kind, value in fields:
        body += struct.pack("<H", len(asf_text(name))) + asf_text(name) + struct.pack("<HH", kind, len(value)) + value
    return asf_object(ASF_FIELDS, body)


def asf_library(fields: list[AsfField], name: bytes = ASF_LIBRARY, stream: int = 0) -> bytes:
    body = struct.pack("<H", len(fields))
    for key, kind, value in fields:
        body += struct.pack("<HHHHI", 0, stream, len(asf_text(key)), kind, len(value)) + asf_text(key) + value
    return asf_object(name, body)


def asf_stream(kind: bytes, number: int) -> bytes:
    return asf_object(ASF_STREAM, kind + bytes(32) + struct.pack("<HI", number, 0))


def asf_picture(kind: int, mime: str, text: str, data: bytes) -> bytes:
    return struct.pack("<BI", kind, len(data)) + asf_text(mime) + asf_text(text) + data


def asf_header(objects: list[bytes]) -> bytes:
    body = b"".join(objects)
    return ASF_HEADER + struct.pack("<QIH", 30 + len(body), len(objects), 0x0201) + body


def asf_extension(inner: bytes) -> bytes:
    reserved = bytes.fromhex("11D2D3ABBAA9CF118EE600C00C205365") + struct.pack("<H", 6)
    return asf_object(ASF_EXTENSION, reserved + struct.pack("<I", len(inner)) + inner)


def with_asf(wma: bytes, objects: list[bytes], inner: bytes = b"") -> bytes:
    """A .wma file with these objects in place of its own tags, and `inner` in the extension of its header."""
    end, pos, kept = struct.unpack_from("<Q", wma, 16)[0], 30, []
    while pos < end:
        name, size = wma[pos : pos + 16], struct.unpack_from("<Q", wma, pos + 16)[0]
        if name == ASF_EXTENSION:
            inner = wma[pos + 46 : pos + size] + inner
        elif name not in (ASF_CONTENT, ASF_FIELDS):
            kept.append(wma[pos : pos + size])
        pos += size
    return asf_header([*kept, asf_extension(inner), *objects]) + wma[end:]


def wanted_asf() -> tuple[list[bytes], bytes]:
    """The fields of WANTED and both pictures: the first value of each field in the header, the others in its extension."""
    fields = [
        ("WM/AlbumTitle", 0, asf_text("Das Album")),
        ("WM/AlbumArtist", 0, asf_text("Alle")),
        ("WM/TrackNumber", 0, asf_text("3/12")),
        ("WM/PartOfSet", 0, asf_text("1/2")),
        ("WM/Year", 0, asf_text("2024-05-17")),
        ("WM/Genre", 0, asf_text("Jazz")),
        ("WM/Composer", 0, asf_text("Comp. Oser")),
        ("WM/Lyrics", 0, asf_text(LYRICS)),
        ("WM/ISRC", 0, asf_text("DEAAA2400001")),
        ("My Field", 0, asf_text("mine")),
        ("WM/EncodingSettings", 0, asf_text("Lavf")),
        ("IsVBR", 2, struct.pack("<I", 1)),
    ]
    library = [("Author", 0, asf_text(a)) for a in ARTISTS[1:]] + [("WM/Genre", 0, asf_text("Own Genre")), ("My Field", 0, asf_text("and mine"))]
    library += [("WM/Picture", 1, asf_picture(*FRONT)), ("WM/Picture", 1, asf_picture(*BACK))]
    return [asf_content(WANTED["TITLE"][0], ARTISTS[0], "", WANTED["COMMENT"][0], ""), asf_fields(fields)], asf_library(library)


def ebml(name: int, body: bytes | str | int) -> bytes:
    if isinstance(body, int):
        body = body.to_bytes(max(1, (body.bit_length() + 7) // 8), "big")
    if isinstance(body, str):
        body = body.encode()
    length = next(n for n in range(1, 9) if len(body) < (1 << (7 * n)) - 1)
    return name.to_bytes((name.bit_length() + 7) // 8, "big") + (len(body) | 1 << (7 * length)).to_bytes(length, "big") + body


def mkv_field(name: str, value: str | bytes, *inside: bytes) -> bytes:
    return ebml(0x67C8, ebml(0x45A3, name) + ebml(0x447A, "und") + ebml(0x4485 if isinstance(value, bytes) else 0x4487, value) + b"".join(inside))


def mkv_tag(targets: dict[int, int | str] | list[tuple[int, int | str]], *fields: bytes) -> bytes:
    """`targets` by their identifiers: 0x68CA is the level (50 album, 30 track), 0x63C5 the track, 0x63C4 the chapter."""
    pairs = targets.items() if isinstance(targets, dict) else targets
    return ebml(0x7373, ebml(0x63C0, b"".join(ebml(k, v) for k, v in pairs)) + b"".join(fields))


def mkv_track(mka: bytes) -> int:
    """The number by which tags name the first track of a file that FFmpeg wrote."""
    at = mka.index(bytes.fromhex("d7810173c5")) + 5  # after the number of the track
    return int.from_bytes(mka[at + 1 : at + 1 + (mka[at] & 0x7F)], "big")


def mkv_attachment(name: str, mime: str, text: str, data: bytes) -> bytes:
    about = ebml(0x467E, text) if text else b""
    return ebml(0x61A7, about + ebml(0x466E, name) + ebml(0x4660, mime) + ebml(0x465C, data) + ebml(0x46AE, 77))


def with_mkv(mka: bytes, *elements: bytes) -> bytes:
    """A .mka file with more elements at the end of its segment, which is the end of the file."""
    at = mka.index(bytes.fromhex("18538067")) + 4
    assert mka[at] == 1, mka[at : at + 8]
    size = int.from_bytes(mka[at + 1 : at + 8], "big")
    extra = b"".join(elements)
    if size != (1 << 56) - 1:  # not a live recording, which does not know its size
        assert at + 8 + size == len(mka)
        size += len(extra)
    return mka[: at + 1] + size.to_bytes(7, "big") + mka[at + 8 :] + extra


def wanted_mkv(lists: int = 1) -> list[bytes]:
    """The fields of WANTED at the levels that the format describes, in one list of tags or in two, and both pictures."""
    sets = mkv_tag({0x68CA: 60}, mkv_field("TOTAL_PARTS", "2"))
    album = mkv_tag({0x68CA: 50, 0x63CA: "ALBUM"}, mkv_field("TITLE", "Das Album"), mkv_field("ARTIST", "Alle"), mkv_field("PART_NUMBER", "1"), mkv_field("TOTAL_PARTS", "12"), mkv_field("GENRE", "of the album"))
    fields = [("TITLE", v) for v in WANTED["TITLE"]] + [("ARTIST", v) for v in ARTISTS] + [("GENRE", v) for v in WANTED["GENRE"]]
    fields += [("PART_NUMBER", "3"), ("DATE_RELEASED", "2024-05-17"), ("COMPOSER", "Comp. Oser"), ("COMMENT", WANTED["COMMENT"][0]), ("LYRICS", LYRICS), ("ISRC", "DEAAA2400001")]
    fields += [("My Field", v) for v in WANTED["My Field"]]
    track = mkv_tag({0x68CA: 30}, *(mkv_field(*f) for f in fields))
    pictures = mkv_attachment("cover.png", "image/png", FRONT[2], PNG) + mkv_attachment("Back.jpg", "image/jpeg", "", JPEG) + mkv_attachment("a.ttf", "font/ttf", "", b"font")
    tags = [sets + album + track] if lists == 1 else [sets + album, track]
    return [ebml(0x1941A469, pictures), *(ebml(0x1254C367, t) for t in tags)]


def silent_ape(frames: int) -> bytes:
    """A Monkey's Audio file of one frame of silence, which needs no entropy coder."""
    header = struct.pack("<HHIIIHHI", 1000, 0, frames, frames, 1, 16, 2, RATE)
    crc = zlib.crc32(bytes(frames * 4)) >> 1
    frame = struct.pack("<II", crc | 0x80000000, 3) + bytes(8)  # both channels are silent
    frame = b"".join(frame[i : i + 4] for i in range(0, len(frame), 4))
    seek_table = struct.pack("<I", 52 + 24 + 4)
    descriptor = b"MAC " + struct.pack("<HHIIIIIII", 3990, 0, 52, len(header), len(seek_table), 0, len(frame), 0, 0) + bytes(16)
    return descriptor + header + seek_table + frame


# ---------------------------------------------------------------------------------------------------------------- main


def main() -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser()
    parser.add_argument("--takc", default=None)
    parser.add_argument("--require-ffmpeg", action="store_true")
    parser.add_argument("--require-mutagen", action="store_true")
    args = parser.parse_args()
    takc = os.path.abspath(resolve_takc(args.takc))
    if not os.path.exists(takc):
        print(f"[FAIL] takc binary not found: {takc}")
        return 1
    has_ffmpeg = shutil.which("ffmpeg") is not None and shutil.which("ffprobe") is not None
    try:
        import mutagen
    except ImportError:
        mutagen = None
    if (args.require_ffmpeg and not has_ffmpeg) or (args.require_mutagen and mutagen is None):
        print(f"[FAIL] a required program is missing: FFmpeg {has_ffmpeg}, mutagen {mutagen is not None}")
        return 1

    counts = {"passed": 0, "failed": 0}

    def check(cond: bool, label: str, detail: str = "") -> None:
        counts["passed" if cond else "failed"] += 1
        print(f"  [{'PASS' if cond else 'FAIL'}] {label}" + (f" ({detail})" if detail and not cond else ""))

    def run(*cmd: object, **how: object) -> subprocess.CompletedProcess[bytes]:
        return subprocess.run([*map(str, cmd)], stdin=how.pop("stdin", subprocess.DEVNULL), capture_output=True, **how)

    with tempfile.TemporaryDirectory(prefix="takx_foreign_tags_") as td:
        work = Path(td)
        pcm = make_pcm16_stereo(5000, 3)
        base = {".wav": write_wav_16s, ".aiff": write_aiff_16s, ".caf": write_caf_16s}
        for ext, write in base.items():
            write(work / f"base{ext}", pcm)
        plain = {ext: (work / f"base{ext}").read_bytes() for ext in base}

        def read_flac(path: Path) -> tuple[dict[str, list[str]], list[tuple[int, str, str, bytes]]]:
            tags, _, blocks = extract_flac_blocks(path)
            fields: dict[str, list[str]] = {}
            for key, value in tags:
                fields.setdefault(key, []).append(value)
            pictures = []
            for block in blocks:
                kind, n = struct.unpack_from(">II", block)
                mime, pos = block[8 : 8 + n].decode(), 8 + n
                n = struct.unpack_from(">I", block, pos)[0]
                text, pos = block[pos + 4 : pos + 4 + n].decode(), pos + 4 + n
                pictures.append((kind, mime, text, block[pos + 20 :]))
            return fields, pictures

        def carry(path: Path, *options: str) -> tuple[dict[str, list[str]], list[tuple[int, str, str, bytes]], str]:
            """To .takx and on to .flac: the tags and pictures of that, and what takc says about them."""
            r = run(takc, "-e", "-x", "-p0", "-overwrite", *options, path, work / "x.takx")
            assert r.returncode == 0, r.stderr
            r2 = run(takc, "-d", "-f=flac", "-overwrite", work / "x.takx", work / "x.flac")
            assert r2.returncode == 0, r2.stderr
            return *read_flac(work / "x.flac"), r.stderr.decode(errors="replace")

        def expect(label: str, path: Path, tags: dict[str, list[str]], pictures: list[tuple], *options: str, says: str = "") -> None:
            got, got_pictures, said = carry(path, *options)
            wrong = {k: (got.get(k), tags.get(k)) for k in {*got, *tags} if got.get(k) != tags.get(k)}
            check(
                not wrong and got_pictures == pictures and (says in said if says else "not stored" not in said),
                label,
                f"got and wanted: {str(wrong)[:500]}; pictures {[(p[0], p[1], p[2], len(p[3])) for p in got_pictures]}; says {said[-300:]!r}",
            )

        # =====================================================================
        print("=== 1. ID3 in AIFF and WAV files ===")
        # =====================================================================
        both = [FRONT, BACK]
        for version, encoding, flags, about in (
            (4, 3, 0, "2.4 in UTF-8"),
            (4, 1, 0, "2.4 in UTF-16"),
            (4, 2, 0, "2.4 in UTF-16 without a mark"),
            (3, 1, 0, "2.3 in UTF-16"),
            (3, 1, 0x80, "2.3, unsynchronised"),
            (2, 1, 0, "2.2 in UTF-16"),
        ):
            tag = wanted_id3(version, encoding, flags)
            for ext, order in ((".aiff", ">"), (".wav", "<")):
                path = work / f"in{ext}"
                for name in (b"ID3 ", b"id3 "):
                    path.write_bytes(with_chunks(plain[ext], after=chunk(name, tag, order), order=order))
                    if name == b"ID3 " or version == 4:
                        expect(f"ID3 {about}, chunk {name.decode()!r} of {ext}", path, WANTED, both)
        path = work / "in.wav"
        path.write_bytes(with_chunks(plain[".wav"], before=chunk(b"id3 ", wanted_id3(4, 3))))
        expect("before the audio", path, WANTED, both)
        frames = id3_frame(4, "TIT2", b"\x03T", 0x0000)
        frames += id3_frame(4, "TPE1", unsynchronise(b"\x01\xff\xfeA\0"), 0x0002) + id3_frame(4, "TALB", b"\x07" + synchsafe(2) + b"\x03B", 0x0041)
        path.write_bytes(with_chunks(plain[".wav"], after=chunk(b"id3 ", id3_tag(4, frames))))
        expect("frames with their own unsynchronisation, group and length", path, {"TITLE": ["T"], "ARTIST": ["A"], "ALBUM": ["B"]}, [])
        big = b"\x03" + b"x" * 300
        frames = b"TIT2" + struct.pack(">IH", len(big), 0) + big + id3_frame(4, "TPE1", b"\x03A")
        path.write_bytes(with_chunks(plain[".wav"], after=chunk(b"id3 ", id3_tag(4, frames))))
        expect("sizes that are plain numbers, as some programs write them", path, {"TITLE": ["x" * 300], "ARTIST": ["A"]}, [])
        frames = id3_frame(3, "TCON", b"\x00(17)") + id3_frame(3, "TIPL", b"\0") + id3_frame(3, "IPLS", b"\x00producer\0P\0sax\0S\0")
        frames += id3_frame(3, "WOAR", b"http://a.b/c") + id3_frame(3, "COMM", b"\0engiTunNORM\0 000") + id3_frame(3, "COMM", b"\0engabout\0text")
        frames += id3_frame(3, "UFID", b"http://musicbrainz.org\0abc-1") + id3_frame(3, "TXXX", b"\0MusicBrainz Album Id\0abc-2")
        frames += id3_frame(3, "TSSE", b"\0LAME") + id3_frame(3, "TLEN", b"\0001000")
        path.write_bytes(with_chunks(plain[".wav"], after=chunk(b"id3 ", id3_tag(3, frames))))
        expect(
            "names: known ones as in FLAC files, the others as they are",
            path,
            {
                "GENRE": ["Rock"],
                "PRODUCER": ["P"],
                "PERFORMER": ["S (sax)"],
                "WOAR": ["http://a.b/c"],
                "iTunNORM": [" 000"],
                "COMMENT:about": ["text"],
                "MUSICBRAINZ_TRACKID": ["abc-1"],
                "MUSICBRAINZ_ALBUMID": ["abc-2"],
                "TLEN": ["1000"],
            },
            [],
        )
        frames = id3_frame(2, "TT2", b"\0T") + id3_frame(2, "PIC", b"\0\0\xba")
        path.write_bytes(with_chunks(plain[".wav"], after=chunk(b"ID3 ", id3_tag(2, frames, padding=0))))
        expect("2.2 with a picture that is cut off in the name of its format", path, {"TITLE": ["T"]}, [], says="1 tag field(s) (APIC)")
        huge = bytes((3,)) + b"image/png\0\x03\0" + PNG + bytes(12 << 20)
        frames = id3_frame(4, "TIT2", b"\x03T") + id3_frame(4, "PRIV", b"a\0b") + id3_frame(4, "PRIV", b"c\0d") + id3_frame(4, "GEOB", b"\0\0\0\0x")
        frames += id3_frame(4, "TPE1", b"\x03A", 0x0008) + id3_frame(4, "APIC", huge)
        path.write_bytes(with_chunks(plain[".wav"], after=chunk(b"id3 ", id3_tag(4, frames))))
        expect(
            "one warning names what is not kept",
            path,
            {"TITLE": ["T"]},
            [],
            says=f"4 tag field(s) (GEOB, PRIV (2), TPE1) and 1 picture(s) ({len(PNG) + (12 << 20)} bytes",
        )
        got = carry(path, "--no-tags")
        check(got == ({}, [], ""), "--no-tags takes nothing and says nothing", str(got)[:300])
        got = carry(path, "-tt", "TITLE=Mine")
        check(got[0] == {"TITLE": ["Mine"]}, "-tt wins over the tag of the file", str(got[0]))

        # =====================================================================
        print("=== 2. Other tags of WAV, AIFF and CAF files ===")
        # =====================================================================
        fields = [("INAM", "Töne\0".encode()), ("IART", "Müller\0".encode("latin-1")), ("IPRD", b"Album"), ("ITRK", b"4/9\0"), ("ICRD", b"1999\0")]
        fields += [("ISFT", b"Lavf60\0"), ("ISBJ", b"Subject\0"), ("ICMT", b"a\r\nb\0"), ("IGNR", b"\0")]
        info = {"TITLE": ["Töne"], "ARTIST": ["Müller"], "ALBUM": ["Album"], "TRACKNUMBER": ["4"], "TRACKTOTAL": ["9"], "DATE": ["1999"]}
        info |= {"ISBJ": ["Subject"], "COMMENT": ["a\r\nb"]}
        path.write_bytes(with_chunks(plain[".wav"], before=info_list(fields)))
        expect("LIST INFO", path, info, [])
        path.write_bytes(with_chunks(plain[".wav"], info_list(fields), chunk(b"id3 ", id3_tag(4, id3_frame(4, "TIT2", b"\x03From ID3")))))
        expect("LIST INFO beside ID3, which wins", path, {**info, "TITLE": ["From ID3"]}, [])
        aiff = work / "in.aiff"
        aiff.write_bytes(with_chunks(plain[".aiff"], chunk(b"NAME", b"T", ">") + chunk(b"AUTH", b"A", ">") + chunk(b"ANNO", b"C1", ">") + chunk(b"ANNO", b"C2", ">"), order=">"))
        expect("the text chunks of an AIFF file", aiff, {"TITLE": ["T"], "ARTIST": ["A"], "COMMENT": ["C1", "C2"]}, [])
        caf = work / "in.caf"
        words = b"title\0T\0artist\0A\0approximate duration in seconds\0" + b"1\0"
        caf.write_bytes(plain[".caf"][:8] + b"info" + struct.pack(">QI", 4 + len(words), 3) + words + plain[".caf"][8:])
        expect("the info chunk of a CAF file", caf, {"TITLE": ["T"], "ARTIST": ["A"], "approximate duration in seconds": ["1"]}, [])
        for ext, bytes_ in plain.items():
            (work / f"none{ext}").write_bytes(bytes_)
            expect(f"a {ext} without tags", work / f"none{ext}", {}, [])

        rich = with_chunks(plain[".wav"], info_list(fields), chunk(b"id3 ", wanted_id3(4, 3)))
        path.write_bytes(rich)
        for options in (("-x",), ("-x", "--strict-archival"), ("-tak", "--strict-archival"), ("-tak",)):
            r = run(takc, "-e", *options, "-p0", "-overwrite", path, work / "whole.tak")
            r2 = run(takc, "-d", "-overwrite", work / "whole.tak", work / "whole.wav")
            check(
                r.returncode == r2.returncode == 0 and (work / "whole.wav").read_bytes() == rich,
                f"a WAV file with both comes back byte for byte with {' '.join(options)}",
                f"{r.stderr!r} {r2.stderr!r}",
            )
        music, library, back = work / "music", work / "library", work / "back"
        music.mkdir()
        (music / "a.wav").write_bytes(rich)
        (music / "b.aiff").write_bytes(with_chunks(plain[".aiff"], after=chunk(b"ID3 ", wanted_id3(3, 1), ">"), order=">"))
        r = run(takc, "-e", "-x", "-p0", music, library)
        r2 = run(takc, "-d", "-f=flac", library, back)
        want = {**WANTED, "ISBJ": ["Subject"]}
        check(
            r.returncode == r2.returncode == 0 and read_flac(back / "a.flac") == (want, both) and read_flac(back / "b.flac") == (WANTED, both),
            "a folder: tags and pictures of both files arrive",
            f"{r.stderr[-300:]!r} {read_flac(back / 'a.flac')[0]!r}"[:600],
        )
        r = run(takc, "-d", "-f=wav", library, work / "wav back")
        check(
            r.returncode == 0 and (work / "wav back/a.wav").read_bytes() == rich and b"1 file(s) have tags" in r.stderr,
            "back to .wav: the tags that the .wav file holds itself are not said to be lost",
            f"{r.stderr[-300:]!r}",
        )

        # Damaged tags cost no audio.
        rng = random.Random(1)
        errors = []
        for i in range(60):
            tag = bytearray(wanted_id3(rng.choice((2, 3, 4)), 1))
            for _ in range(rng.randrange(1, 6)):
                tag[rng.randrange(len(tag))] = rng.randrange(256)
            tag = tag[: rng.randrange(len(tag))] if i % 3 == 0 else tag
            path.write_bytes(with_chunks(plain[".wav"], after=chunk(b"id3 ", bytes(tag))))
            r = run(takc, "-e", "-x", "-p0", "-overwrite", path, work / "x.takx")
            r2 = run(takc, "-d", "-overwrite", work / "x.takx", work / "x.wav")
            if r.returncode or r2.returncode or (work / "x.wav").read_bytes() != path.read_bytes():
                errors.append(f"{i}: {r.stderr!r} {r2.stderr!r}")
        check(not errors, "60 damaged tags: every file is converted, and comes back whole", "; ".join(errors[:2]))

        # =====================================================================
        print("=== 3. Formats that FFmpeg decodes ===")
        # =====================================================================
        if not has_ffmpeg:
            print("  [SKIP] FFmpeg is not installed")
        else:
            encoders = run("ffmpeg", "-hide_banner", "-encoders").stdout.decode(errors="replace")
            # Homebrew builds FFmpeg without libvorbis; the encoder of FFmpeg itself has to be asked for.
            vorbis = "libvorbis" if re.search(r"\blibvorbis\b", encoders) else "vorbis"

            def codec_options(codec: str) -> tuple[str, ...]:
                return ("-c:a", codec, "-strict", "-2") if codec == "vorbis" else ("-c:a", codec)

            def encode(name: str, codec: str, *more: object) -> bytes | None:
                if not re.search(rf"\b{codec}\b", encoders):
                    check(not args.require_ffmpeg, f"FFmpeg has the encoder {codec}")
                    return None
                path = work / name
                r = run("ffmpeg", "-nostdin", "-v", "error", "-y", "-i", work / "base.wav", *more, *codec_options(codec), "-map_metadata", "-1", path)
                assert r.returncode == 0, r.stderr
                return path.read_bytes()

            path = work / "tagged.mp3"
            if mp3 := encode("a.mp3", "libmp3lame", "-id3v2_version", "0", "-write_xing", "0"):
                for version, encoding in ((4, 3), (3, 1), (2, 1)):
                    path.write_bytes(wanted_id3(version, encoding) + mp3)
                    expect(f".mp3 with ID3v2.{version}", path, WANTED, both)
                path.write_bytes(mp3 + wanted_ape())
                expect(".mp3 with an APE tag", path, WANTED, [(3, "image/png", "", PNG), (4, "image/jpeg", "", JPEG)])
                id3v1 = b"TAG" + b"Old".ljust(30, b"\0") + b"Band".ljust(30, b"\0") + bytes(30) + b"1987" + bytes(30) + b"\x11"
                path.write_bytes(id3_tag(4, id3_frame(4, "TIT2", b"\x03From ID3")) + mp3 + ape_tag([ape_item("Title", b"From APE"), ape_item("MP3GAIN_MINMAX", b"1,2")]) + id3v1)
                expect(".mp3 with ID3v2, APE and ID3v1 tags: the first one wins", path, {"TITLE": ["From ID3"], "MP3GAIN_MINMAX": ["1,2"]}, [])
                at_end = with_id3_footer(wanted_id3(4, 3, padding=0))
                for before, after, about in ((b"", b"", "alone"), (b"", id3v1, "and ID3v1"), (ape_tag([ape_item("Title", b"APE")]), b"", "after an APE tag"), (b"", ape_tag([ape_item("ITEM", b"x")]) + id3v1, "before an APE tag")):
                    path.write_bytes(mp3 + before + at_end + after)
                    expect(f".mp3 with ID3v2.4 at its end, {about}", path, WANTED | ({"ITEM": ["x"]} if b"ITEM" in after else {}), both)
                path.write_bytes(id3_tag(4, id3_frame(4, "TIT2", b"\x03In front")) + mp3 + with_id3_footer(id3_tag(4, id3_frame(4, "TIT2", b"\x03Behind") + id3_frame(4, "TPE1", b"\x03A"), padding=0)))
                expect(".mp3 with ID3v2 at both ends: the first one wins", path, {"TITLE": ["In front"], "ARTIST": ["A"]}, [])
                path.write_bytes(mp3 + at_end[20:])
                expect(".mp3 with ID3v2.4 at its end, whose start is lost", path, {}, [], says="1 tag field(s) (ID3)")
                path.write_bytes(mp3 + id3v1)
                expect(".mp3 with ID3v1 alone", path, {"TITLE": ["Old"], "ARTIST": ["Band"], "DATE": ["1987"], "GENRE": ["Rock"]}, [])

            path = work / "tagged.wv"
            ape_pictures = [(3, "image/png", "", PNG), (4, "image/jpeg", "", JPEG)]
            if wv := encode("a.wv", "wavpack"):
                bare = wv[: wv.find(b"APETAGEX")] if b"APETAGEX" in wv else wv
                path.write_bytes(bare + wanted_ape())
                expect(".wv with an APE tag", path, WANTED, ape_pictures)
            path = work / "tagged.ape"
            path.write_bytes(silent_ape(2048) + wanted_ape())
            expect(".ape with an APE tag", path, WANTED, ape_pictures)

            path = work / "tagged.wma"
            if wma := encode("a.wma", "wmav2"):
                path.write_bytes(with_asf(wma, *wanted_asf()))
                expect(".wma with fields in all three places", path, WANTED, both)
                if mutagen is not None:
                    from mutagen import asf as m_asf

                    audio = m_asf.ASF(path)
                    seen = ([str(v) for v in audio["Author"]], [str(v) for v in audio["WM/Genre"]], [bytes(v.value) for v in audio["WM/Picture"]])
                    check(seen == (ARTISTS, WANTED["GENRE"], [asf_picture(*FRONT), asf_picture(*BACK)]), "mutagen reads the same from that .wma file", str(seen)[:400])
                odd = [("WM/Track", 3, struct.pack("<I", 4)), ("WM/IsCompilation", 2, struct.pack("<I", 1)), ("WM/Binary", 1, b"ab"), ("WM/BeatsPerMinute", 0, asf_text("120")), ("MusicBrainz/Album Id", 0, asf_text("abc"))]
                path.write_bytes(with_asf(wma, [asf_fields(odd)], asf_library([("WM/UniqueFileIdentifier", 0, asf_text("x")), ("WM/Rating", 5, b"\2\0")], ASF_METADATA)))
                want = {"TRACKNUMBER": ["5"], "COMPILATION": ["1"], "BPM": ["120"], "MUSICBRAINZ_ALBUMID": ["abc"], "WM/UniqueFileIdentifier": ["x"], "WM/Rating": ["2"]}
                expect(".wma: numbers, the old track number that counts from 0, and a value that is named", path, want, [], says="1 tag field(s) (WM/Binary)")
                path.write_bytes(with_asf(wma, [asf_fields([("WM/TrackNumber", 3, struct.pack("<I", 7)), ("WM/Track", 3, struct.pack("<I", 6))])]))
                expect(".wma with both track numbers", path, {"TRACKNUMBER": ["7"]}, [])
                # FFmpeg gives the streams the numbers 1 and 2; the first audio is the one that is converted.
                two = encode("two.wma", "wmav2", "-i", work / "base.wav", "-map", "0:a", "-map", "1:a")
                lists = b"".join(asf_library([("Author", 0, asf_text(text))], name, n) for name in (ASF_METADATA, ASF_LIBRARY) for n, text in ((2, "Other"), (1, "This one"), (0, "All")))
                for about, data in (("two audio streams", two), ("one audio stream", wma)):
                    path.write_bytes(with_asf(data, [], lists))
                    expect(f".wma with {about}: fields of each stream, and of the file", path, {"ARTIST": ["This one", "All"] if data is two else ["Other", "This one", "All"]}, [])

            path = work / "tagged.mka"
            for about, more in (("", ()), (", recorded live", ("-live", "1"))):
                if not (mka := encode("a.mka", "flac", *more)):
                    continue
                path.write_bytes(with_mkv(mka, *wanted_mkv()))
                expect(f".mka{about} with fields of track, album and set", path, WANTED, both)
                path.write_bytes(with_mkv(mka, *wanted_mkv(lists=2)))
                expect(f".mka{about} with the fields of the track in a second list", path, WANTED, both)
                plain_fields = [("TITLE", "T"), *(("ARTIST", a) for a in ARTISTS), ("ALBUM", "L"), ("album_artist", "Alle"), ("track", "3/12"), ("ENCODER", "x")]
                tags = mkv_tag({}, *(mkv_field(*f) for f in plain_fields)) + mkv_tag({0x63C4: 5}, mkv_field("TITLE", "Chapter 1")) + mkv_tag({}, mkv_field("RAW", b"ab"))
                path.write_bytes(with_mkv(mka, ebml(0x1254C367, tags)))
                want = {"TITLE": ["T"], "ARTIST": ARTISTS, "ALBUM": ["L"], "ALBUMARTIST": ["Alle"], "TRACKNUMBER": ["3"], "TRACKTOTAL": ["12"]}
                expect(f".mka{about} without levels, as FFmpeg writes it, and values that are named", path, want, [], says="2 tag field(s) (RAW, TITLE of a chapter)")
                nested = mkv_tag({0x68CA: 50}, mkv_field("TITLE", "Album, The", mkv_field("SORT_WITH", "Album"))) + mkv_tag({0x68CA: 30}, mkv_field("ARTIST", "A", mkv_field("INSTRUMENTS", "Sax")))
                path.write_bytes(with_mkv(mka, ebml(0x1254C367, nested)))
                expect(f".mka{about}: fields inside others", path, {"ALBUM": ["Album, The"], "ALBUMSORT": ["Album"], "ARTIST": ["A"], "ARTIST/INSTRUMENTS": ["Sax"]}, [])
                track = mkv_track(mka)
                shared = mkv_tag([(0x63C5, track ^ 1), (0x63C5, track)], mkv_field("GENRE", "Jazz")) + mkv_tag({0x63C5: track ^ 1}, mkv_field("GENRE", "Other"), mkv_field("ARTIST", "Other"))
                path.write_bytes(with_mkv(mka, ebml(0x1254C367, shared)))
                expect(f".mka{about}: a tag of two tracks, and one of another track", path, {"GENRE": ["Jazz"]}, [])
                path.write_bytes(with_mkv(mka, *[ebml(0x1549A966, ebml(0x7BA9, "T"))] * 2))
                expect(f".mka{about}: the title of the file, in a part that is there twice", path, {"TITLE": ["T"]}, [])
                path.write_bytes(mka)
                expect(f".mka{about} without tags", path, {}, [])

            # What takc writes itself, by way of a .flac file with all of WANTED
            (work / "in.aiff").write_bytes(with_chunks(plain[".aiff"], after=chunk(b"ID3 ", wanted_id3(4, 3), ">"), order=">"))
            r = run(takc, "-e", "-x", "-p0", "-overwrite", work / "in.aiff", work / "all.takx")
            assert r.returncode == 0, r.stderr
            for name, codec, options in (("t.mp3", "libmp3lame", ()), ("t.m4a", "alac", ()), ("a.m4a", "aac", ("-oc=aac",))):
                if not re.search(rf"\b{codec}\b", encoders):
                    continue
                r = run(takc, "-d", "-overwrite", f"-f={name[-3:]}", *options, work / "all.takx", work / name)
                got, pictures, said = carry(work / name)
                named = [k for k in ("TITLE", "ARTIST", "ALBUM", "ALBUMARTIST", "TRACKNUMBER", "TRACKTOTAL", "DISCNUMBER", "DISCTOTAL", "GENRE", "DATE", "COMPOSER", "LYRICS")]
                wrong = {k: got.get(k) for k in named if got.get(k) != WANTED[k]}
                check(
                    r.returncode == 0 and not wrong and [p[3] for p in pictures] == [PNG, JPEG],
                    f"to {name} ({codec}) and back: the common fields and both pictures",
                    f"{wrong}; {[(p[0], len(p[3])) for p in pictures]}; {said[-200:]!r} {r.stderr[-200:]!r}",
                )
                if name == "t.mp3":
                    head = (work / name).read_bytes()[:4096]
                    check(b"USLT" in head and b"\x03USLT\0" not in head, "the lyrics are in the frame that players look for")

            (work / "cover.png").write_bytes(PNG)
            for name, codec, more in (
                ("t.mka", "flac", ("-attach", work / "cover.png", "-metadata:s:t", "mimetype=image/png")),
                ("t.wma", "wmav2", ()),
                ("t.ogg", vorbis, ()),
                ("t.opus", "libopus", ()),
                ("t.tta", "tta", ()),
                ("f.mp3", "libmp3lame", ()),
            ):
                if not re.search(rf"\b{codec}\b", encoders):
                    check(not args.require_ffmpeg, f"FFmpeg has the encoder {codec}")
                    continue
                r = run("ffmpeg", "-nostdin", "-v", "error", "-y", "-i", work / "base.wav", *more, *codec_options(codec), "-metadata", "title=Töne", "-metadata", f"LYRICS={LYRICS}", "-metadata", "album_artist=Alle", work / name)
                assert r.returncode == 0, r.stderr
                got, pictures, said = carry(work / name)
                wrong = {k: got.get(k) for k, v in (("TITLE", ["Töne"]), ("LYRICS", [LYRICS]), ("ALBUMARTIST", ["Alle"])) if got.get(k) != v}
                if name == "t.tta":
                    wrong = {}  # FFmpeg writes an APE tag there, or none
                check(
                    not wrong and [p[3] for p in pictures] == ([PNG] if name == "t.mka" else []) and "ENCODER" not in got,
                    f"{name}, tagged by FFmpeg",
                    f"{str(wrong)[:300]}; {[(p[0], p[1], len(p[3])) for p in pictures]}; {said[-200:]!r}",
                )

        # =====================================================================
        print("=== 4. mutagen writes the tags, and reads them from the .flac file ===")
        # =====================================================================
        if mutagen is None or not has_ffmpeg:
            print("  [SKIP] mutagen or FFmpeg is not installed")
        else:
            from mutagen import aiff as m_aiff
            from mutagen import apev2, asf, flac, id3, monkeysaudio, mp3 as m_mp3, mp4, oggopus, oggvorbis, trueaudio, wave, wavpack

            def write_id3(audio: object) -> None:
                if audio.tags is None:
                    audio.add_tags()
                tags = audio.tags
                tags.add(id3.TIT2(3, WANTED["TITLE"]))
                tags.add(id3.TPE1(3, ARTISTS))
                tags.add(id3.TPE2(1, ["Alle"]))
                tags.add(id3.TRCK(0, ["3/12"]))
                tags.add(id3.TCON(3, WANTED["GENRE"]))
                tags.add(id3.TDRC(3, ["2024-05-17"]))
                tags.add(id3.USLT(3, "eng", "", LYRICS))
                tags.add(id3.TXXX(3, "My Field", WANTED["My Field"]))
                for kind, mime, text, data in both:
                    tags.add(id3.APIC(3, mime, kind, text, data))
                audio.save()

            def write_ape(audio: object) -> None:
                if audio.tags is None:
                    audio.add_tags()
                for key, name in (("TITLE", "Title"), ("ARTIST", "Artist"), ("ALBUMARTIST", "Album Artist"), ("GENRE", "Genre"), ("DATE", "Year"), ("LYRICS", "Lyrics"), ("My Field", "My Field")):
                    audio.tags[name] = WANTED[key]
                audio.tags["Track"] = "3/12"
                for name, data in (("Cover Art (Front)", PNG), ("Cover Art (Back)", JPEG)):
                    audio.tags[name] = apev2.APEValue(b"cover\0" + data, apev2.BINARY)
                audio.save()

            def write_vorbis(audio: object) -> None:
                for key in ("TITLE", "ARTIST", "ALBUMARTIST", "GENRE", "DATE", "LYRICS", "TRACKNUMBER", "TRACKTOTAL", "My Field"):
                    audio[key] = WANTED[key]
                blocks = []
                for kind, mime, text, data in both:
                    p = flac.Picture()
                    p.type, p.mime, p.desc, p.data = kind, mime, text, data
                    blocks.append(base64.b64encode(p.write()).decode())
                audio["METADATA_BLOCK_PICTURE"] = blocks
                audio.save()

            def write_mp4(audio: object) -> None:
                if audio.tags is None:
                    audio.add_tags()
                for name, key in (("\xa9nam", "TITLE"), ("\xa9ART", "ARTIST"), ("aART", "ALBUMARTIST"), ("\xa9gen", "GENRE"), ("\xa9day", "DATE"), ("\xa9lyr", "LYRICS")):
                    audio.tags[name] = WANTED[key]
                audio.tags["trkn"] = [(3, 12)]
                audio.tags["----:com.apple.iTunes:My Field"] = [v.encode() for v in WANTED["My Field"]]
                audio.tags["covr"] = [mp4.MP4Cover(PNG, mp4.MP4Cover.FORMAT_PNG), mp4.MP4Cover(JPEG, mp4.MP4Cover.FORMAT_JPEG)]
                audio.save()

            def write_asf(audio: object) -> None:
                for name, key in (("Title", "TITLE"), ("Author", "ARTIST"), ("WM/AlbumArtist", "ALBUMARTIST"), ("WM/Genre", "GENRE"), ("WM/Year", "DATE"), ("WM/Lyrics", "LYRICS"), ("My Field", "My Field")):
                    audio[name] = WANTED[key]
                audio["WM/TrackNumber"] = ["3/12"]
                audio["WM/Picture"] = [asf.ASFByteArrayAttribute(asf_picture(*p)) for p in both]
                audio.save()

            subset = {k: WANTED[k] for k in ("TITLE", "ARTIST", "ALBUMARTIST", "GENRE", "DATE", "LYRICS", "TRACKNUMBER", "TRACKTOTAL", "My Field")}
            untyped = [(3, m, "", d) for _, m, _, d in both]
            (work / "m.wav").write_bytes(plain[".wav"])
            (work / "m.aiff").write_bytes(plain[".aiff"])
            (work / "m.ape").write_bytes(silent_ape(2048))
            for name, codec, opener, writer, pictures in (
                ("m.wav", "", wave.WAVE, write_id3, both),
                ("m.aiff", "", m_aiff.AIFF, write_id3, both),
                ("m.ape", "", monkeysaudio.MonkeysAudio, write_ape, ape_pictures),
                ("m.mp3", "libmp3lame", m_mp3.MP3, write_id3, both),
                ("m.tta", "tta", trueaudio.TrueAudio, write_id3, both),
                ("m.wv", "wavpack", wavpack.WavPack, write_ape, ape_pictures),
                ("m.ogg", vorbis, oggvorbis.OggVorbis, write_vorbis, both),
                ("m.opus", "libopus", oggopus.OggOpus, write_vorbis, both),
                ("m.m4a", "alac", mp4.MP4, write_mp4, untyped),
                ("m2.m4a", "aac", mp4.MP4, write_mp4, untyped),
                ("m.wma", "wmav2", asf.ASF, write_asf, both),
            ):
                if codec and encode(name, codec) is None:
                    continue
                writer(opener(work / name))
                carry(work / name)
                out = flac.FLAC(work / "x.flac")
                got = {k: v for k, v in out.tags.as_dict().items()} if out.tags else {}
                seen = [(p.type, p.mime, p.desc, p.data) for p in out.pictures]
                want = {k.lower(): v for k, v in subset.items()}
                wrong = {k: (got.get(k), want.get(k)) for k in {*got, *want} if got.get(k) != want.get(k)}
                check(not wrong and seen == pictures, f"{name} ({codec or opener.__name__})", f"{str(wrong)[:400]}; {[(p[0], p[1], p[2], len(p[3])) for p in seen]}")

    print(f"\nTotal: {counts['passed']} passed, {counts['failed']} failed")
    return 1 if counts["failed"] else 0


if __name__ == "__main__":
    sys.exit(main())
