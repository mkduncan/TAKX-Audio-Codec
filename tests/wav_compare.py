# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Compare two WAV files by audio payload and format chunk.

Usage: wav_compare.py A.wav B.wav [--strict]

Without --strict only the 'fmt ' and 'data' chunks are compared, so that
harmless container differences (LIST/INFO chunks, trailing pad bytes, chunk
ordering) do not report a failure.  --strict compares the whole files.

Exit status: 0 identical, 1 different, 2 unreadable input.
"""

import struct
import sys


def read_chunks(path):
    with open(path, 'rb') as f:
        data = f.read()
    if len(data) < 12 or data[:4] != b'RIFF' or data[8:12] != b'WAVE':
        raise ValueError('%s: not a RIFF/WAVE file' % path)
    pos, chunks = 12, {}
    while pos + 8 <= len(data):
        cid = data[pos:pos + 4].decode('latin-1')
        size = struct.unpack('<I', data[pos + 4:pos + 8])[0]
        chunks[cid] = data[pos + 8:pos + 8 + size]
        pos += 8 + size + (size & 1)
    return chunks, data


def main():
    strict = '--strict' in sys.argv[1:]
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if len(args) != 2:
        print('usage: wav_compare.py A.wav B.wav [--strict]')
        return 2
    try:
        a_chunks, a_raw = read_chunks(args[0])
        b_chunks, b_raw = read_chunks(args[1])
    except (OSError, ValueError) as exc:
        print('error:', exc)
        return 2

    if strict:
        same = a_raw == b_raw
        print('%s: files %s (%d vs %d bytes)' % (
            'identical' if same else 'DIFFER', 'match' if same else 'differ',
            len(a_raw), len(b_raw)))
        return 0 if same else 1

    parts = []
    ok = True
    for tag, name in (('fmt ', 'fmt'), ('data', 'audio')):
        av, bv = a_chunks.get(tag), b_chunks.get(tag)
        same = av == bv
        ok = ok and same
        detail = '' if same else ' (%d vs %d bytes)' % (len(av or b''), len(bv or b''))
        parts.append('%s %s%s' % (name, 'ok' if same else 'DIFFERS', detail))
    whole = 'identical' if a_raw == b_raw else 'header/tail differ'
    print('%s; whole file %s' % (', '.join(parts), whole))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
