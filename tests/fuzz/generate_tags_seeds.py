#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Generate the seeds under tests/fuzz/corpus/tags/: small files of every format whose tags takc reads."""

from __future__ import annotations

import base64
import json
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from test_foreign_tags import (  # noqa: E402
    ARTISTS,
    ASF_AUDIO,
    ASF_VIDEO,
    JPEG,
    LYRICS,
    PNG,
    ape_item,
    ape_tag,
    asf_extension,
    asf_fields,
    asf_header,
    asf_library,
    asf_stream,
    asf_text,
    chunk,
    ebml,
    id3_frame,
    id3_tag,
    info_list,
    mkv_attachment,
    mkv_field,
    mkv_tag,
    synchsafe,
    wanted_ape,
    wanted_asf,
    wanted_id3,
    wanted_mkv,
    with_id3_footer,
)


def riff(*chunks: bytes) -> bytes:
    body = b"WAVE" + b"".join(chunks)
    return b"RIFF" + struct.pack("<I", len(body)) + body


def aiff(*chunks: bytes) -> bytes:
    body = b"AIFF" + b"".join(chunks)
    return b"FORM" + struct.pack(">I", len(body)) + body


def picture_block(kind: int, mime: bytes, text: bytes, data: bytes) -> bytes:
    return struct.pack(">II", kind, len(mime)) + mime + struct.pack(">I", len(text)) + text + bytes(16) + struct.pack(">I", len(data)) + data


def vorbis_comments(fields: list[bytes]) -> bytes:
    return struct.pack("<I", 4) + b"seed" + struct.pack("<I", len(fields)) + b"".join(struct.pack("<I", len(f)) + f for f in fields)


def ogg(packets: list[bytes]) -> bytes:
    out = b""
    for number, packet in enumerate(packets):
        lacing = bytes([255] * (len(packet) // 255) + [len(packet) % 255])
        pages = [lacing[i : i + 255] for i in range(0, len(lacing), 255)]
        for part in pages:
            size = sum(part)
            out += b"OggS\0" + bytes((0 if number else 2,)) + bytes(8) + struct.pack("<III", 7, number, 0) + bytes((len(part),)) + part + packet[:size]
            packet = packet[size:]
    return out


def box(name: bytes, body: bytes) -> bytes:
    return struct.pack(">I", 8 + len(body)) + name + body


def mp4_data(kind: int, *values: bytes) -> bytes:
    return b"".join(box(b"data", struct.pack(">II", kind, 0) + value) for value in values)


def mp4() -> bytes:
    items = box(b"\xa9nam", mp4_data(1, b"T")) + box(b"\xa9ART", mp4_data(1, *(a.encode() for a in ARTISTS)))
    items += box(b"trkn", mp4_data(0, struct.pack(">4H", 0, 3, 12, 0))) + box(b"disk", mp4_data(0, struct.pack(">3H", 0, 1, 2)))
    items += box(b"gnre", mp4_data(0, b"\0\x12")) + box(b"cpil", mp4_data(21, b"\1")) + box(b"tmpo", mp4_data(21, b"\0\x78"))
    items += box(b"covr", mp4_data(14, PNG) + mp4_data(13, JPEG)) + box(b"\xa9too", mp4_data(1, b"Encoder"))
    items += box(b"----", box(b"mean", bytes(4) + b"com.apple.iTunes") + box(b"name", bytes(4) + b"My Field") + mp4_data(1, b"mine", b"and mine"))
    meta = bytes(4) + box(b"hdlr", bytes(8) + b"mdirappl" + bytes(9)) + box(b"ilst", items)
    return box(b"ftyp", b"M4A " + bytes(4)) + box(b"moov", box(b"mvhd", bytes(20)) + box(b"udta", box(b"meta", meta)))


def mkv(*elements: bytes, has_size: bool = True) -> bytes:
    head = ebml(0x1A45DFA3, ebml(0x4282, "matroska"))
    tracks = ebml(0x1654AE6B, ebml(0xAE, ebml(0x73C5, 9) + ebml(0x83, 2) + ebml(0x536E, "Stereo")))
    cluster = ebml(0xE7, 0) + ebml(0xA3, b"\x81\0\0\x80audio")
    body = tracks + (ebml(0x1F43B675, cluster) if has_size else bytes.fromhex("1F43B675FF") + cluster) + b"".join(elements)
    return head + (ebml(0x18538067, body) if has_size else bytes.fromhex("1853806701FFFFFFFFFFFFFF") + body)


def main() -> None:
    corpus = Path(__file__).resolve().parent / "corpus" / "tags"
    corpus.mkdir(parents=True, exist_ok=True)
    fields = [b"TITLE=T", *(b"artist=" + a.encode() for a in ARTISTS), b"LYRICS=" + LYRICS.encode()]
    pictures = [picture_block(3, b"image/png", b"front", PNG), picture_block(4, b"image/jpeg", b"", JPEG)]
    fields_and_pictures = fields + [b"METADATA_BLOCK_PICTURE=" + base64.b64encode(p) for p in pictures]
    comments = vorbis_comments(fields_and_pictures)
    info = info_list([("INAM", b"T\0"), ("IART", b"M\xfcller\0"), ("ITRK", b"4/9\0"), ("ISFT", b"x\0"), ("ISBJ", b"s\0")])
    flags = id3_frame(4, "TPE1", b"\x01\xff\x00\xfeA\0", 0x0002) + id3_frame(4, "TALB", b"\x07" + synchsafe(2) + b"\x03B", 0x0041)
    flags += id3_frame(4, "TCON", b"\0(17)(18)Own") + id3_frame(4, "TIPL", b"\0producer\0P\0sax\0S\0") + id3_frame(4, "GEOB", b"\0\0\0\0x")
    flags += id3_frame(4, "UFID", b"http://musicbrainz.org\0abc") + id3_frame(4, "WXXX", b"\0shop\0http://a.b") + id3_frame(4, "TDRC", b"\x032024")
    id3v1 = b"TAG" + bytes(125)
    dsf_tag = id3_tag(3, id3_frame(3, "TIT2", b"\0T") + id3_frame(3, "TYER", b"\x002024") + id3_frame(3, "TDAT", b"\x001705"), padding=4)
    words = b"title\0T\0artist\0A\0"
    probe = {
        "format": {"tags": {"title": "T\nzwei ♫", "encoder": "x", "track": "3/12"}},
        "streams": [
            {"index": 0, "codec_type": "audio", "tags": {"Artist": "A"}},
            {"index": 1, "codec_type": "video", "disposition": {"attached_pic": 1}, "tags": {"comment": "Cover (front)", "title": "x"}},
        ],
    }
    seeds = {
        "seed_id3v22.bin": wanted_id3(2, 1),
        "seed_id3v22_cut_picture.bin": id3_tag(2, id3_frame(2, "PIC", b"\0\0\xba"), padding=0),
        "seed_id3v23.bin": wanted_id3(3, 1),
        "seed_id3v23_unsynchronised.bin": wanted_id3(3, 1, 0x80),
        "seed_id3v24.bin": wanted_id3(4, 3),
        "seed_id3v24_utf16be.bin": wanted_id3(4, 2),
        "seed_id3v24_frame_flags.bin": id3_tag(4, flags),
        "seed_ape.bin": b"audio" + wanted_ape(),
        "seed_ape_id3v1.bin": b"audio" + ape_tag([ape_item("Title", b"T"), ape_item("Own", b"x", 1), ape_item("Link", b"http://a.b", 2)]) + id3v1,
        "seed_ogg_vorbis.bin": ogg([b"\x01vorbis" + bytes(23), b"\x03vorbis" + comments + b"\1"]),
        "seed_ogg_opus.bin": ogg([b"OpusHead" + bytes(11), b"OpusTags" + comments]),
        "seed_ogg_flac.bin": ogg([b"\x7fFLAC" + bytes(46), b"\x04\0\0\0" + vorbis_comments(fields), b"\x86\0\0\0" + pictures[0]]),
        "seed_riff.bin": riff(chunk(b"fmt ", bytes(16)), info, chunk(b"data", bytes(8)), chunk(b"id3 ", id3_tag(4, id3_frame(4, "TIT2", b"\x03T")))),
        "seed_aiff.bin": aiff(chunk(b"COMM", bytes(18), ">"), chunk(b"NAME", b"T", ">"), chunk(b"ANNO", b"C", ">"), chunk(b"ID3 ", id3_tag(3, id3_frame(3, "TPE1", b"\0A")), ">")),
        "seed_caf.bin": b"caff\0\1\0\0" + b"info" + struct.pack(">QI", 4 + len(words), 2) + words + b"data" + struct.pack(">q", -1) + bytes(8),
        "seed_dsf.bin": b"DSD " + struct.pack("<QQQ", 28, 28 + len(dsf_tag), 28) + dsf_tag,
        "seed_mp4.bin": mp4(),
        "seed_id3v24_at_end.bin": b"audio" + with_id3_footer(wanted_id3(4, 3, padding=0)) + ape_tag([ape_item("Title", b"T")]) + id3v1,
        "seed_asf.bin": asf_header([*wanted_asf()[0], asf_extension(wanted_asf()[1])]),
        "seed_asf_numbers.bin": asf_header([asf_fields([("WM/Track", 3, bytes(4)), ("WM/IsCompilation", 2, b"\1\0\0\0"), ("B", 1, b"x"), ("WM/Genre", 0, asf_text("(17)"))])]),
        "seed_asf_streams.bin": asf_header([asf_extension(asf_library([("Author", 0, asf_text("A"))], stream=1) + asf_library([("Author", 0, asf_text("B"))], stream=2)), asf_stream(ASF_VIDEO, 1), asf_stream(ASF_AUDIO, 2)]),
        "seed_mkv.bin": mkv(*wanted_mkv()),
        "seed_mkv_live.bin": mkv(
            ebml(0x1549A966, ebml(0x7BA9, "T")),
            ebml(0x1254C367, mkv_tag({0x63C5: 9}, mkv_field("ARTIST", "A", mkv_field("SORT_WITH", "B"))) + mkv_tag({0x63C4: 1}, mkv_field("TITLE", b"x")) + mkv_tag({0x63CA: "ALBUM"}, mkv_field("TITLE", "L"))),
            ebml(0x1941A469, mkv_attachment("x.jpg", "", "front", JPEG)),
            has_size=False,
        ),
        "seed_ffprobe.json": json.dumps(probe).encode(),
    }
    for name, data in seeds.items():
        (corpus / name).write_bytes(data)
    print(f"{len(seeds)} seeds, {sum(map(len, seeds.values()))} bytes")


if __name__ == "__main__":
    main()
