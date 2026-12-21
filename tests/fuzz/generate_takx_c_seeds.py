#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Generate deterministic seeds under tests/fuzz/corpus/takx_c/ for takx_rewrite_tags fuzzing."""

from __future__ import annotations

import argparse
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib

CHUNK_WAVE_META = 0x01
CHUNK_SEEK_TABLE = 0x02
CHUNK_TAGS = 0x03
CHUNK_AUDIO_FRAME = 0x10
CHUNK_FOOTER = 0xFF

FLAG_HAS_WAVE_META = 0x01
FLAG_HAS_SEEK_TABLE = 0x02
FLAG_HAS_MD5 = 0x04
FLAG_HAS_TAGS = 0x10


def make_chunk(chunk_type: int, payload: bytes) -> bytes:
    hdr = struct.pack("<BQ", chunk_type, len(payload))
    crc = zlib.crc32(hdr + payload) & 0xFFFFFFFF
    return hdr + payload + struct.pack("<I", crc)


def make_wave_meta(head: bytes, tail: bytes = b"") -> bytes:
    return struct.pack("<QQ", len(head), len(tail)) + head + tail


def make_tags_payload(tags: list[tuple[str, str]]) -> bytes:
    out = bytearray(struct.pack("<I", len(tags)))
    for k, v in tags:
        kb = k.encode("utf-8")
        vb = v.encode("utf-8")
        out += struct.pack("<II", len(kb), len(vb)) + kb + vb
    return bytes(out)


def parse_chunks(takx_bytes: bytes) -> tuple[bytes, list[tuple[int, bytes]], bytes]:
    hdr = takx_bytes[:34]
    if hdr[:4] != b"TKX2":
        raise ValueError("Expected TKX2 magic")
    off = 34
    chunks: list[tuple[int, bytes]] = []
    while off < len(takx_bytes):
        ctype = takx_bytes[off]
        if ctype == CHUNK_FOOTER:
            return hdr, chunks, takx_bytes[off : off + 49]
        plen = struct.unpack_from("<Q", takx_bytes, off + 1)[0]
        off += 9
        payload = takx_bytes[off : off + plen]
        off += plen + 4
        chunks.append((ctype, payload))
    raise ValueError("Missing TKX2 footer")


def patch_footer(footer: bytes, seek_off: int) -> bytes:
    fb = bytearray(footer)
    struct.pack_into("<Q", fb, 17, seek_off)
    fcrc = zlib.crc32(bytes(fb[:41])) & 0xFFFFFFFF
    struct.pack_into("<I", fb, 41, fcrc)
    return bytes(fb)


def wrap_seed(stream_bytes: bytes, sel: int, mode_base: int = 0x08) -> bytes:
    """Append [sel, mode_trailer] so fuzz_takx_c_decode enters exercise_rewrite_tags_raw with exact sel."""
    mode = (mode_base | 0x08) & 0xFF
    total_len = len(stream_bytes) + 2
    trailer = mode ^ (total_len & 0xFF)
    return stream_bytes + bytes([sel & 0xFF, trailer & 0xFF])


def assemble_stream(hdr: bytes, chunks: list[tuple[int, bytes]], footer: bytes, rebuild_seek: bool = True) -> bytes:
    out = bytearray(hdr)
    seek_entries: list[tuple[int, int, int]] = []
    for ctype, payload in chunks:
        if ctype == CHUNK_SEEK_TABLE:
            continue
        if ctype == CHUNK_AUDIO_FRAME and len(payload) >= 12:
            f_start, f_n = struct.unpack_from("<QI", payload, 0)
            seek_entries.append((f_start, len(out), f_n))
        out += make_chunk(ctype, payload)
    seek_off = 0
    if rebuild_seek and (hdr[5] & FLAG_HAS_SEEK_TABLE):
        seek_off = len(out)
        if not seek_entries:
            st_payload = bytearray(struct.pack("<I", 0))
        else:
            st_payload = bytearray(struct.pack("<IQ", len(seek_entries), seek_entries[0][1]))
            prev_off = seek_entries[0][1]
            for _f_start, f_off, f_n in seek_entries:
                st_payload += struct.pack("<IH", f_off - prev_off, f_n - 1)
                prev_off = f_off
        out += make_chunk(CHUNK_SEEK_TABLE, bytes(st_payload))
    out += patch_footer(footer, seek_off)
    return bytes(out)


def patch_header(hdr: bytes, flags: int, total_samples: int) -> bytes:
    hb = bytearray(hdr)
    hb[5] = flags & 0xFF
    struct.pack_into("<Q", hb, 18, total_samples)
    hcrc = zlib.crc32(bytes(hb[:30])) & 0xFFFFFFFF
    struct.pack_into("<I", hb, 30, hcrc)
    return bytes(hb)


def generate_seeds(repo_root: Path, takc_bin: Path, out_dir: Path) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    src_wav = repo_root / "tests" / "fixtures" / "wavs" / "my_s16_44_st.wav"
    if not src_wav.is_file():
        raise FileNotFoundError(f"Missing fixture WAV: {src_wav}")

    with tempfile.TemporaryDirectory(prefix="takx_c_seeds_") as td:
        base_takx = Path(td) / "base.takx"
        # Encode full multi-frame fixture with SeekTable, WaveMeta, and exact MD5.
        subprocess.run(
            [str(takc_bin), "-e", "-x", "-p0", "-tn1", "-overwrite", str(src_wav), str(base_takx)],
            check=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
        base_bytes = base_takx.read_bytes()

    hdr, chunks, footer = parse_chunks(base_bytes)
    wave_chunks = [(t, p) for t, p in chunks if t == CHUNK_WAVE_META]
    audio_chunks = [(t, p) for t, p in chunks if t == CHUNK_AUDIO_FRAME]
    if not wave_chunks:
        fake_head = b"RIFF" + struct.pack("<I", 36) + b"WAVE"
        wave_chunks = [(CHUNK_WAVE_META, make_wave_meta(fake_head))]
    if not audio_chunks:
        raise ValueError("Expected at least one AudioFrame from takc")

    # Keep all audio chunks so the embedded PCM MD5 matches on every valid seed.
    kept_audio = audio_chunks
    total_samples = sum(struct.unpack_from("<I", p, 8)[0] for _, p in kept_audio)
    hdr_clean = patch_header(
        hdr,
        hdr[5] | FLAG_HAS_WAVE_META | FLAG_HAS_SEEK_TABLE | FLAG_HAS_TAGS,
        total_samples,
    )
    foot_b = bytearray(footer)
    struct.pack_into("<Q", foot_b, 1, total_samples)
    struct.pack_into("<Q", foot_b, 9, len(kept_audio))
    foot_clean = bytes(foot_b)

    # 1. Valid multi-frame stream with SeekTable + WaveMeta + TagMeta (normal rewrite + verify, allow_seek=1, n_req=3)
    basic_tags = make_tags_payload([("TITLE", "Seed MultiFrame"), ("ARTIST", "TAK-X")])
    s_mf = assemble_stream(hdr_clean, wave_chunks + [(CHUNK_TAGS, basic_tags)] + kept_audio, foot_clean)
    (out_dir / "seed_rewrite_seektable_multiframe.bin").write_bytes(wrap_seed(s_mf, sel=0x19))

    # 2. Same valid stream with sel triggering test_invalid + inject_fail + 8-offset read/write fault sweep
    (out_dir / "seed_rewrite_seektable_faults.bin").write_bytes(wrap_seed(s_mf, sel=0x9F))

    # 3. Clear all tags (n_req = 0, allow_seek = 1, test_invalid = 1)
    (out_dir / "seed_rewrite_clear_tags.bin").write_bytes(wrap_seed(s_mf, sel=0x05))

    # 4. Many tags (32 long-key/long-value tags in stream; sel requests many-tag rewrite with long keys + duplicates)
    many_tags = [(f"LONG_SEED_TAG_KEY_{i:02d}_METADATA", f"VALUE_{i:02d}_" + ("X" * 32)) for i in range(32)]
    s_many = assemble_stream(hdr_clean, wave_chunks + [(CHUNK_TAGS, make_tags_payload(many_tags))] + kept_audio, foot_clean)
    (out_dir / "seed_rewrite_many_tags.bin").write_bytes(wrap_seed(s_many, sel=0x7D, mode_base=0x0C))

    # 5. Near-limit (~128 KiB TagMeta payload) within libFuzzer's 1 MiB input cap
    big_val = "A" * 4000
    big_tags = [(f"NEAR_LIMIT_TAG_KEY_{i:02d}", big_val) for i in range(32)]
    s_big = assemble_stream(hdr_clean, wave_chunks + [(CHUNK_TAGS, make_tags_payload(big_tags))] + kept_audio, foot_clean)
    (out_dir / "seed_rewrite_near_limit.bin").write_bytes(wrap_seed(s_big, sel=0x39))

    # 6. CRC-valid WaveMeta AFTER AudioFrame (hits !saw_audio false branch at takx_c.cpp:1250)
    s_wma = assemble_stream(hdr_clean, kept_audio + wave_chunks, foot_clean)
    (out_dir / "seed_rewrite_wmeta_after_audio.bin").write_bytes(wrap_seed(s_wma, sel=0x11))

    # 7. CRC-valid malformed WaveMeta (triggers validate_wave_meta exception -> catch at takx_c.cpp:1288)
    bad_wm = [(CHUNK_WAVE_META, b"\x01\x02\x03")]
    s_bwm = assemble_stream(hdr_clean, bad_wm + kept_audio, foot_clean, rebuild_seek=False)
    (out_dir / "seed_rewrite_bad_wmeta_crc_ok.bin").write_bytes(wrap_seed(s_bwm, sel=0x11))

    # 8. CRC-valid AudioFrame with f_n == 0 (hits takx_c.cpp:1260)
    bad_af_zero = [(CHUNK_AUDIO_FRAME, struct.pack("<QI", 0, 0) + b"\x00\x00")]
    s_af0 = assemble_stream(hdr_clean, wave_chunks + bad_af_zero, foot_clean, rebuild_seek=False)
    (out_dir / "seed_rewrite_bad_frame_samples_zero.bin").write_bytes(wrap_seed(s_af0, sel=0x11))

    # 9. CRC-valid AudioFrame with f_n == 0xFFFFFFFF (> kMaxFrameSamples, hits takx_c.cpp:1260)
    bad_af_over = [(CHUNK_AUDIO_FRAME, struct.pack("<QI", 0, 0xFFFFFFFF) + b"\x00\x00")]
    s_afo = assemble_stream(hdr_clean, wave_chunks + bad_af_over, foot_clean, rebuild_seek=False)
    (out_dir / "seed_rewrite_bad_frame_samples_over.bin").write_bytes(wrap_seed(s_afo, sel=0x11))

    # 10. Valid 34-byte header only (0 chunks -> hits ReadResult::Eof at takx_c.cpp:1182)
    (out_dir / "seed_rewrite_header_only_eof.bin").write_bytes(wrap_seed(hdr_clean, sel=0x11))

    # 11. Valid multi-frame stream with FLAG_HAS_SEEK_TABLE cleared (had_seek_table == false)
    hdr_no_st = patch_header(
        hdr,
        (hdr[5] & ~FLAG_HAS_SEEK_TABLE) | FLAG_HAS_WAVE_META | FLAG_HAS_TAGS,
        total_samples,
    )
    s_no_st = assemble_stream(hdr_no_st, wave_chunks + [(CHUNK_TAGS, basic_tags)] + kept_audio, foot_clean, rebuild_seek=False)
    (out_dir / "seed_rewrite_no_seektable.bin").write_bytes(wrap_seed(s_no_st, sel=0x19))

    # 12. Valid multi-frame stream with NO WaveMeta (AudioFrame first) + sweep_faults (flush_tags fail in kChunkAudioFrame)
    hdr_no_wm = patch_header(
        hdr,
        (hdr[5] & ~FLAG_HAS_WAVE_META) | FLAG_HAS_SEEK_TABLE | FLAG_HAS_TAGS,
        total_samples,
    )
    s_no_wm = assemble_stream(hdr_no_wm, kept_audio, foot_clean, rebuild_seek=True)
    (out_dir / "seed_rewrite_no_wmeta_faults.bin").write_bytes(wrap_seed(s_no_wm, sel=0x9B))

    # 13. Valid header + footer only (0 audio frames, empty seek table) + sweep_faults (flush_tags fail in kChunkFooter)
    hdr_hf = patch_header(hdr, (hdr[5] & ~FLAG_HAS_WAVE_META) | FLAG_HAS_SEEK_TABLE, 0)
    foot_hf = bytearray(foot_clean)
    struct.pack_into("<Q", foot_hf, 1, 0)
    struct.pack_into("<Q", foot_hf, 9, 0)
    s_hf = assemble_stream(hdr_hf, [], bytes(foot_hf), rebuild_seek=True)
    (out_dir / "seed_rewrite_header_footer_only_faults.bin").write_bytes(wrap_seed(s_hf, sel=0x9B))

    # 14. EOF in footer body (hits frr == ReadResult::Eof at takx_c.cpp:1189)
    (out_dir / "seed_rewrite_eof_in_footer.bin").write_bytes(wrap_seed(hdr_clean + bytes([CHUNK_FOOTER]) + b"\x00" * 10, sel=0x11))

    # 15. EOF in chunk length header (hits lrr == ReadResult::Eof at takx_c.cpp:1220)
    (out_dir / "seed_rewrite_eof_in_chunk_len.bin").write_bytes(wrap_seed(hdr_clean + bytes([CHUNK_AUDIO_FRAME]) + b"\x01\x02\x03", sel=0x11))

    # 16. EOF in chunk payload (hits prr == ReadResult::Eof at takx_c.cpp:1228)
    (out_dir / "seed_rewrite_eof_in_payload.bin").write_bytes(wrap_seed(hdr_clean + struct.pack("<BQ", CHUNK_AUDIO_FRAME, 20) + b"\x00" * 5, sel=0x11))

    # 17. EOF in chunk CRC (hits crr == ReadResult::Eof at takx_c.cpp:1233)
    (out_dir / "seed_rewrite_eof_in_crc.bin").write_bytes(wrap_seed(hdr_clean + struct.pack("<BQ", CHUNK_AUDIO_FRAME, 12) + b"\x00" * 12 + b"\xaa\xbb", sel=0x11))

    # 18. Oversized WaveMeta length (> kMaxMetaChunkBytes = 256 MiB)
    (out_dir / "seed_rewrite_oversized_wmeta_len.bin").write_bytes(wrap_seed(hdr_clean + struct.pack("<BQ", CHUNK_WAVE_META, (256 * 1024 * 1024) + 1), sel=0x11))

    # 19. Oversized AudioFrame length (> kMaxFrameChunkBytes = 64 MiB)
    (out_dir / "seed_rewrite_oversized_frame_len.bin").write_bytes(wrap_seed(hdr_clean + struct.pack("<BQ", CHUNK_AUDIO_FRAME, (64 * 1024 * 1024) + 1), sel=0x11))

    # 20. CRC-valid short AudioFrame (plen = 4 < 12, hits takx_c.cpp:1257)
    s_short_af = assemble_stream(hdr_clean, wave_chunks + [(CHUNK_AUDIO_FRAME, b"\x01\x02\x03\x04")], foot_clean, rebuild_seek=False)
    (out_dir / "seed_rewrite_short_audio_frame.bin").write_bytes(wrap_seed(s_short_af, sel=0x11))

    # 21. CRC-valid unknown chunk type (0x55, hits takx_c.cpp:1283)
    s_unk = assemble_stream(hdr_clean, wave_chunks + [(0x55, b"\x01\x02\x03\x04")], foot_clean, rebuild_seek=False)
    (out_dir / "seed_rewrite_unknown_chunk_type.bin").write_bytes(wrap_seed(s_unk, sel=0x11))

    # 22. Truncated 16-byte header (hits EOF in header read at takx_c.cpp:1153)
    (out_dir / "seed_rewrite_eof_in_header.bin").write_bytes(wrap_seed(hdr_clean[:16], sel=0x11))

    for p in sorted(out_dir.glob("seed_rewrite_*.bin")):
        print(f"WROTE {p.name}: {p.stat().st_size:,} bytes")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--takc", type=Path, required=True, help="Path to built takc binary")
    ap.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parent.parent.parent)
    ap.add_argument("--out-dir", type=Path, default=None)
    args = ap.parse_args()
    out_dir = args.out_dir or (args.repo_root / "tests" / "fuzz" / "corpus" / "takx_c")
    generate_seeds(args.repo_root.resolve(), args.takc.resolve(), out_dir.resolve())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
