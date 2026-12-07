# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Make deliberately damaged copies of a TAK file for decoder integrity tests.

Usage: damage_tak.py corrupt-frame  IN.tak OUT.tak
       damage_tak.py truncate      IN.tak OUT.tak BYTES
       damage_tak.py cut-last-frame IN.tak OUT.tak
       damage_tak.py corrupt-wave-header IN.tak OUT.tak
       damage_tak.py corrupt-block IN.tak OUT.tak TYPE
       damage_tak.py flip-md5      IN.tak OUT.tak

corrupt-frame flips a byte inside the encoded payload of the second frame,
truncate drops BYTES from the end of the file, cut-last-frame removes the final
frame along a frame boundary (every remaining frame is still valid),
corrupt-wave-header alters a byte of the original WAV header stored in the
wave-data block, leaving that block's CRC stale (the audio frames are intact),
corrupt-block does the same to a named block (stream-info, wave-data,
last-frame, md5), and flip-md5 alters the stored digest while keeping the
block's CRC valid.
"""

import sys


def metadata_blocks(data):
    """Return (blocks, audio_start), each block being (type, offset, size)."""
    if len(data) < 8 or data[:4] != b'tBaK':
        raise ValueError('not a TAK file')
    pos, blocks = 4, []
    while pos + 4 <= len(data):
        kind = data[pos] & 0x7F
        size = data[pos + 1] | (data[pos + 2] << 8) | (data[pos + 3] << 16)
        if pos + 4 + size > len(data):
            raise ValueError('truncated metadata block')
        blocks.append((kind, pos, size))
        pos += 4 + size
        if kind == 0:
            return blocks, pos
    raise ValueError('no end marker')


def corrupt_frame(data):
    """Flip one byte well inside a later frame's encoded payload."""
    _, start = metadata_blocks(data)
    syncs = [i for i in range(start + 2, len(data) - 1)
             if data[i] == 0xFF and data[i + 1] == 0xA0]
    if len(syncs) < 2:
        raise ValueError('need at least two frames')
    # A non-first frame header is 8 bytes, so +16 is inside its payload; any
    # payload byte is covered by that frame's CRC.
    off = syncs[1] + 16
    if off >= len(data):
        raise ValueError('frame too short to corrupt')
    data[off] ^= 0xFF


def cut_last_frame(data):
    """Remove the final frame, cutting exactly at its first byte."""
    blocks, start = metadata_blocks(data)
    last = [b for b in blocks if b[0] == 7]
    if not last:
        raise ValueError('no last-frame block')
    off = last[0][1] + 4
    frame_offset = int.from_bytes(data[off:off + 5], 'little')
    cut = start + frame_offset
    if frame_offset <= 0 or cut >= len(data):
        raise ValueError('bad last-frame offset')
    return data[:cut]


def crc24(payload):
    """The CRC-24 TAK stores in metadata blocks (big-endian on disk)."""
    crc = 0xB704CE
    for byte in payload:
        crc ^= byte << 16
        for _ in range(8):
            crc <<= 1
            if crc & 0x1000000:
                crc ^= 0x1864CFB
    crc &= 0xFFFFFF
    # tak_crc.cpp returns this value with its three bytes swapped.
    return ((crc & 0xFF) << 16) | (crc & 0xFF00) | ((crc >> 16) & 0xFF)


def corrupt_wave_header(data):
    """Flip a byte of the WAV header stored in the wave-data block."""
    blocks, _ = metadata_blocks(data)
    swd = [b for b in blocks if b[0] == 3]
    if not swd:
        raise ValueError('no wave-data block')
    payload = swd[0][1] + 4
    head_len = int.from_bytes(data[payload:payload + 3], 'little')
    if head_len < 24:
        raise ValueError('stored header too short')
    # Offset 20 of a WAV header is the fmt chunk size field.
    data[payload + 6 + 20] ^= 0xFF


BLOCK_TYPES = {'stream-info': 1, 'wave-data': 3, 'last-frame': 7, 'md5': 6}


def corrupt_block(data, kind_name):
    """Flip a byte inside a metadata block's payload, leaving its CRC stale."""
    if kind_name not in BLOCK_TYPES:
        raise ValueError('unknown block %r' % kind_name)
    blocks, _ = metadata_blocks(data)
    found = [b for b in blocks if b[0] == BLOCK_TYPES[kind_name]]
    if not found:
        raise ValueError('no %s block' % kind_name)
    _, offset, size = found[0]
    if size <= 3:
        raise ValueError('%s block has no payload' % kind_name)
    data[offset + 4] ^= 0xFF


def flip_md5(data):
    """Corrupt the stored digest but keep the block's own CRC valid."""
    blocks, _ = metadata_blocks(data)
    md5_blocks = [b for b in blocks if b[0] == 6]
    if not md5_blocks:
        raise ValueError('no MD5 block')
    payload = md5_blocks[0][1] + 4
    if md5_blocks[0][2] < 19:
        raise ValueError('MD5 block too short')
    data[payload] ^= 0xFF
    data[payload + 16:payload + 19] = crc24(bytes(data[payload:payload + 16])).to_bytes(3, 'big')


def main():
    if len(sys.argv) < 4:
        print(__doc__.strip())
        return 2

    cmd, src, dst = sys.argv[1], sys.argv[2], sys.argv[3]
    with open(src, 'rb') as f:
        data = bytearray(f.read())

    try:
        if cmd == 'corrupt-frame':
            corrupt_frame(data)
            out = data
        elif cmd == 'truncate':
            if len(sys.argv) != 5:
                raise ValueError('truncate needs a byte count')
            drop = int(sys.argv[4])
            if drop <= 0 or drop >= len(data) // 2:
                raise ValueError('bad truncation length')
            out = data[:-drop]
        elif cmd == 'cut-last-frame':
            out = cut_last_frame(data)
        elif cmd == 'corrupt-wave-header':
            corrupt_wave_header(data)
            out = data
        elif cmd == 'corrupt-block':
            if len(sys.argv) != 5:
                raise ValueError('corrupt-block needs a block name')
            corrupt_block(data, sys.argv[4])
            out = data
        elif cmd == 'flip-md5':
            flip_md5(data)
            out = data
        else:
            print(__doc__.strip())
            return 2
    except (ValueError, IndexError, OSError) as exc:
        print('error:', exc)
        return 2

    with open(dst, 'wb') as f:
        f.write(out)
    print('%s: %s -> %s (%d bytes)' % (cmd, src, dst, len(out)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
