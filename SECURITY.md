# Security Policy

## Scope & Threat Model

`takc` and its static libraries (`takx_core`, `tak_io`, `takdec_core`, `takenc_core`) parse untrusted binary audio streams and container headers (`.takx`, `.takxc`, `.tak`, `.takc`, `.wav`, `.rf64`, `.w64`, `.aiff`, `.aifc`, `.caf`, `.au`, `.flac`, `.qoa`, and APEv2/VorbisComment/TagMeta metadata).

Maliciously crafted or truncated files are explicitly within our threat model. The parser contract on malformed inputs is to reject them cleanly with a non-zero exit status (or `std::runtime_error` in the library API) without buffer over-reads/over-writes, signed integer overflow UB, unbounded upfront reservations, infinite loops, or partial output files left on disk.

When the optional FFmpeg bridge (`--backend=auto` or `--backend=ffmpeg`) is invoked for Tier-2 formats, `takc` resolves the executable from `PATH` and launches `ffmpeg`/`ffprobe` directly via OS process-creation APIs (`CreateProcessW` on Windows, `fork`/`execvp` on POSIX) without invoking a command shell, preventing shell command injection via filenames or tag values.

## Enforced Controls & Testing

- **Integrity checks**: All `.takx` / `.takxc` headers, chunks, and footers are checked with IEEE CRC-32; `.tak` frames and metadata blocks are checked with CRC-24.
- **Bounds-checked parsing**: Container, frame, metadata, and native I/O parsers read through `takx::ByteReader` using subtraction-based bounds checks (`n <= remaining`) so 32-bit and 64-bit length additions cannot wrap.
- **Validated limits & bounded arithmetic**: Chunk lengths (256 MiB for `WaveMeta`, 64 MiB for all other TAK-X chunks), channel counts (1..32), sample layouts (`block_align`, bit depths), initial vector reservations (capped by input size and 64 MiB), Levinson expansion (`|a[j]| <= 2^44` via 128-bit arithmetic), and IIR/LPC sample safety limits (`|v| <= 2^42`, checked without `std::abs(INT64_MIN)`) are validated prior to allocation or indexing.
- **Sanitizer & fuzz coverage**: The Clang ASan+UBSan (`-fsanitize=address,undefined`, `UBSAN_OPTIONS=halt_on_error=1`) suite exercises:
  - C++ unit regression tests covering crafted `.takx`, `.takxc`, `.tak`, `.wav`/RF64, `.aiff`, `.w64`, `.caf`, `.flac`, and `.qoa` inputs;
  - `tests/conformance/` malformed vectors asserting normal error exit codes and expected error diagnostics;
  - `tests/test_sanitizers.py` structured header/length mutations, truncation cuts, and CRC-recomputed bit-flip mutations across `.takx`, `.takxc`, `.tak`, `.takc`, `.wav`, RF64, `.w64`, `.aiff`, `.caf`, `.au`, `.flac`, and `.qoa`;
  - Structure-aware libFuzzer targets under `tests/fuzz/` (`fuzz_takx_decode`, `fuzz_takxc_decode`, `fuzz_tak_decode`, `fuzz_io_containers`).

## Supported Versions

Security fixes are applied to the latest release on the `main` branch (`2.2.x`; versions `<= 2.1.1` are affected by the parser defects listed under `Security` in `CHANGELOG.md`).

## Reporting a Vulnerability

Please **do not** open a public GitHub issue for suspected security vulnerabilities (such as out-of-bounds reads/writes, heap corruption, integer overflows leading to crash/RCE, or command-injection flaws).

To report a vulnerability privately:
- Submit a private advisory via **GitHub Private Vulnerability Reporting** (**Security** tab -> **Report a vulnerability**).
- Alternatively, contact the repository owner (`@mkduncan`) directly through the contact links published on [https://mkduncan.github.io](https://mkduncan.github.io) or the GitHub profile [https://github.com/mkduncan](https://github.com/mkduncan).

Please include:
- A minimal reproducing input file (or generator script) and exact `takc` command line.
- Compiler, OS, architecture, and commit hash (or `takc -version` output).
- Any ASan/UBSan stack trace or crash log if available.

You can expect an acknowledgment within 7 days and coordinated disclosure once a fix is verified.
