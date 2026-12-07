# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Remove the SimpleWaveData (0x03) metadata block from a TAK file.

Usage: strip_wave_data.py IN.tak OUT.tak

Decoders fall back to writing a header of their own for such streams, which is
what this makes testable against the reference decoder.
"""

import sys


def main():
    if len(sys.argv) != 3:
        print('usage: strip_wave_data.py IN.tak OUT.tak')
        return 2

    with open(sys.argv[1], 'rb') as f:
        data = f.read()
    if len(data) < 8 or data[:4] != b'tBaK':
        print('error: not a TAK file')
        return 2

    out = bytearray(data[:4])
    pos, removed = 4, 0
    while pos + 4 <= len(data):
        kind = data[pos] & 0x7F
        size = data[pos + 1] | (data[pos + 2] << 8) | (data[pos + 3] << 16)
        if kind == 3:
            removed += 1
            pos += 4 + size
            continue
        out += data[pos:pos + 4 + size]
        pos += 4 + size
        if kind == 0:
            if removed == 0:
                print('no wave data block found')
                return 1
            out += data[pos:]          # audio frames follow the end marker
            break

    with open(sys.argv[2], 'wb') as f:
        f.write(out)
    print('removed %d wave data block(s), %d -> %d bytes' % (removed, len(data), len(out)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
