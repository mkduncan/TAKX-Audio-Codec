# Security Policy

## Scope & Threat Model

`takc` and its static libraries (`takx_core`, `tak_io`, `takdec_core`, `takenc_core`) parse untrusted binary audio streams and container headers (`.takx`, `.takxc`, `.tak`, `.takc`, `.wav`, `.rf64`, `.w64`, `.aiff`, `.aifc`, `.caf`, `.au`, `.flac`, `.qoa`, and APEv2/VorbisComment/TagMeta metadata).

Maliciously crafted or truncated files are explicitly within our threat model. Expected behavior on malformed inputs is a clean error return with zero memory corruption, zero undefined behavior, zero unbounded allocations, and no partial output files left behind.

When the optional FFmpeg bridge (`--backend=auto` or `--backend=ffmpeg`) is invoked for Tier-2 formats, `takc` launches `ffmpeg`/`ffprobe` directly via OS process-creation APIs (`CreateProcessW` on Windows, `fork`/`execvp` on POSIX) without invoking a command shell, preventing shell command injection via filenames or tag values.

## Hardening & Fuzzing in CI

- All `.takx` / `.takxc` headers, chunks, and footers are protected by IEEE CRC-32; `.tak` frames and metadata blocks are protected by CRC-24.
- Chunk, frame, sample-rate, channel-count, and predictor-order limits are checked before allocation.
- The `Linux ASan + UBSan Fuzzing (Clang)` CI job compiles `takc` with `-fsanitize=address,undefined` and runs `tests/test_sanitizers.py`, exercising edge cases, truncation cuts, and CRC-recomputed bit-flip mutations across TAK-X and native container/codec parsers.

## Supported Versions

Security fixes are applied to the latest release on the `main` branch (`2.1.x`).

## Reporting a Vulnerability

Please **do not** open a public GitHub issue for suspected security vulnerabilities (such as out-of-bounds reads/writes, heap corruption, integer overflows leading to crash/RCE, or command-injection flaws).

To report a vulnerability privately:
- Contact the repository owner (`@mkduncan`) directly through the contact links published on [https://mkduncan.github.io](https://mkduncan.github.io) or the GitHub profile [https://github.com/mkduncan](https://github.com/mkduncan).
- If **GitHub Private Vulnerability Reporting** is enabled on this repository's **Security** tab ("Report a vulnerability"), you may submit a private advisory there as well.

Please include:
- A minimal reproducing input file (or generator script) and exact `takc` command line.
- Compiler, OS, architecture, and commit hash (or `takc -version` output).
- Any ASan/UBSan stack trace or crash log if available.

You can expect an acknowledgment within 7 days and coordinated disclosure once a fix is verified.
