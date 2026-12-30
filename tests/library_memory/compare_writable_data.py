#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Compares the writable data of a program that links the library with that of one that does not.

Windows takes the memory for it when the program starts, also when the library is never called. The numbers are the
virtual sizes of the writable sections (PE, as `dumpbin /headers` prints them) or segments (ELF).

    compare_writable_data.py <program> <the same without the library>
"""
from __future__ import annotations

import struct
import sys
from pathlib import Path

LIMIT = 256 << 10


def writable_bytes(program: Path) -> int | None:
    data = program.read_bytes()
    total = 0
    if data[:2] == b"MZ":
        pe = struct.unpack_from("<I", data, 0x3C)[0]
        sections, optional_size = struct.unpack_from("<H", data, pe + 6)[0], struct.unpack_from("<H", data, pe + 20)[0]
        for i in range(sections):
            section = pe + 24 + optional_size + 40 * i
            if struct.unpack_from("<I", data, section + 36)[0] & 0x80000000:  # IMAGE_SCN_MEM_WRITE
                total += struct.unpack_from("<I", data, section + 8)[0]
        return total
    if data[:6] == b"\x7fELF\x02\x01":
        offset, (size, count) = struct.unpack_from("<Q", data, 32)[0], struct.unpack_from("<HH", data, 54)
        for i in range(count):
            kind, flags = struct.unpack_from("<II", data, offset + size * i)
            if kind == 1 and flags & 2:  # PT_LOAD, PF_W
                total += struct.unpack_from("<Q", data, offset + size * i + 40)[0]
        return total
    return None


def main() -> int:
    program, baseline = Path(sys.argv[1]), Path(sys.argv[2])
    with_library, without = writable_bytes(program), writable_bytes(baseline)
    if with_library is None or without is None:
        print("SKIP: only for programs of Windows and 64-bit Linux")
        return 0
    more = with_library - without
    print(f"{with_library} bytes of writable data with the library, {without} without: {more} more, limit {LIMIT}")
    return 0 if 0 < more < LIMIT else 1


if __name__ == "__main__":
    raise SystemExit(main())
