# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Generate the WAV fixtures used by tests/takdecomp_matrix.sh.

Usage: make_wavs.py OUTDIR

Creates:
  odd8.wav   8-bit mono, 8000 Hz, 1001 data bytes (odd payload -> pad byte)
  list16.wav 16-bit stereo with a LIST/INFO chunk before the data chunk
  list24.wav 24-bit stereo (WAVE_FORMAT_EXTENSIBLE) with a LIST/INFO chunk
  aligned16.wav 16-bit stereo 44100 Hz, 11025 frames (exactly one -p2 frame)
  empty16.wav 16-bit stereo with a data chunk of zero bytes (no audio samples)
"""

import os
import struct
import sys


def samples(nch, bps, nframes):
    data = bytearray()
    for i in range(nframes):
        for c in range(nch):
            v = int(8000 * ((i * (c + 3)) % 97 - 48) / 48.0)
            if bps == 16:
                data += struct.pack('<h', v)
            elif bps == 24:
                data += struct.pack('<i', v << 8)[:3]
            else:
                data.append((v >> 8) + 128)
    return bytes(data)


def write_wav(path, nch, rate, bps, nframes, list_chunk=False):
    ba = nch * (bps // 8)
    data = samples(nch, bps, nframes)

    if bps > 16:
        fmt = struct.pack('<HHIIHH', 0xFFFE, nch, rate, rate * ba, ba, bps)
        fmt += struct.pack('<HHI', 22, bps, 0x3 if nch == 2 else (1 << nch) - 1)
        fmt += bytes([0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
                      0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71])
    else:
        fmt = struct.pack('<HHIIHH', 1, nch, rate, rate * ba, ba, bps)

    body = b'WAVE' + b'fmt ' + struct.pack('<I', len(fmt)) + fmt
    if list_chunk:
        info = b'INFOISFT' + struct.pack('<I', 8) + b'tak test'
        body += b'LIST' + struct.pack('<I', len(info)) + info
    body += b'data' + struct.pack('<I', len(data)) + data
    if len(data) & 1:
        body += b'\x00'

    with open(path, 'wb') as f:
        f.write(b'RIFF' + struct.pack('<I', len(body)) + body)


def verify(path, odd, has_list, extensible):
    """Fail if a fixture lost the property the matrix relies on it for."""
    with open(path, 'rb') as f:
        blob = f.read()
    at = blob.index(b'data')
    data_size = struct.unpack('<I', blob[at + 4:at + 8])[0]
    fmt_size = struct.unpack('<I', blob[16:20])[0]
    tag = struct.unpack('<H', blob[20:22])[0]

    problems = []
    if (data_size % 2 == 1) != odd:
        problems.append('data size %d' % data_size)
    if (b'LIST' in blob) != has_list:
        problems.append('LIST chunk %s' % ('missing' if has_list else 'unexpected'))
    if (fmt_size == 40) != extensible:
        problems.append('fmt size %d' % fmt_size)
    if extensible and tag != 0xFFFE:
        problems.append('format tag 0x%04x' % tag)

    if problems:
        raise SystemExit('%s: %s' % (path, ', '.join(problems)))
    print('  %s: fmt=%d data=%d%s%s' % (os.path.basename(path), fmt_size, data_size,
                                        ' odd' if odd else '', ' LIST' if has_list else ''))


def main():
    if len(sys.argv) != 2:
        print('usage: make_wavs.py OUTDIR')
        return 2
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)

    write_wav(os.path.join(out, 'odd8.wav'), 1, 8000, 8, 1001)
    write_wav(os.path.join(out, 'list16.wav'), 2, 44100, 16, 1000, list_chunk=True)
    write_wav(os.path.join(out, 'list24.wav'), 2, 44100, 24, 500, list_chunk=True)
    write_wav(os.path.join(out, 'aligned16.wav'), 2, 44100, 16, 11025)
    write_wav(os.path.join(out, 'empty16.wav'), 2, 44100, 16, 0)

    # Self-check: these properties are the whole point of the fixtures.
    verify(os.path.join(out, 'odd8.wav'), odd=True, has_list=False, extensible=False)
    verify(os.path.join(out, 'list16.wav'), odd=False, has_list=True, extensible=False)
    verify(os.path.join(out, 'list24.wav'), odd=False, has_list=True, extensible=True)
    verify(os.path.join(out, 'aligned16.wav'), odd=False, has_list=False, extensible=False)
    verify(os.path.join(out, 'empty16.wav'), odd=False, has_list=False, extensible=False)
    return 0


if __name__ == '__main__':
    sys.exit(main())
