# Security Policy

## Scope & Threat Model

`takc` and its static libraries (`takx_core`, `tak_io`, `takdec_core`, `takenc_core`) parse untrusted binary audio streams and container headers (`.takx`, `.takxc`, `.tak`, `.takc`, `.wav`, `.rf64`, `.w64`, `.aiff`, `.aifc`, `.caf`, `.au`, `.flac`, `.qoa`, and APEv2/VorbisComment/TagMeta metadata).

Maliciously crafted or truncated files are explicitly within our threat model. The parser design goal on malformed inputs is clean rejection with a non-zero exit status (or `std::runtime_error` in the library API) while preventing out-of-bounds access, signed integer overflow, unbounded upfront allocations, infinite loops, and partial output files left on disk. Any deviation from that behavior is treated as a security bug.

When the optional FFmpeg bridge (`--backend=auto` or `--backend=ffmpeg`) is invoked for Tier-2 formats, `takc` resolves the executable from sanitized `PATH` (`SearchPathW` on Windows; `PATH` lookup via `execvp` on POSIX) and launches `ffmpeg`/`ffprobe` directly via OS process-creation APIs (`CreateProcessW` on Windows, `fork`/`execvp` on POSIX) without invoking a command shell.

## Enforced Controls & Testing

- **Integrity checks**: All `.takx` / `.takxc` headers, chunks, and footers are checked with IEEE CRC-32; `.tak` frames and metadata blocks are checked with CRC-24.
- **Bounds-checked parsing**: TAK-X container, metadata, integer/float frame parsers (`src/takx/`) and native container header readers (`src/io/pcm_containers.cpp`) read through `takx::ByteReader` using subtraction-based bounds checks (`n <= remaining`). The rANS residual decoder (`include/takx/takx_rans_decode.hpp`), FLAC/ADPCM sample loops, `TKST` seek-index parser (`include/tak_decoder/seek_index.hpp`), and TAK 2.3.3 decoder (`src/tak_compat/`) use explicit subtraction and division bounds checks.
- **Validated limits & bounded arithmetic**: Chunk lengths (`256 MiB` for `WaveMeta`, `64 MiB` for all other TAK-X chunks, read incrementally in `64 KiB` slabs so truncated inputs do not trigger large upfront allocations), cumulative `TagMeta` totals (`65,536` entries / `64 MiB`), channel counts (`1..32`), sample layouts (`block_align`, bit depths), FLAC/QOA/ADPCM initial vector reservations (capped by input size and `64 MiB`), Levinson expansion (`|a[j]| <= 2^48` via 128-bit arithmetic), MS-ADPCM adaptation (`int64_t` prediction, `delta` clamped to `[16, 2,796,202]`), and IIR/LPC sample safety limits (`|v| <= 2^42`, checked without `std::abs(INT64_MIN)`) are validated prior to allocation or indexing.
- **Sanitizer & fuzz coverage**: The Clang ASan+UBSan (`-fsanitize=address,undefined`, `UBSAN_OPTIONS=halt_on_error=1`) suite exercises:
  - C++ unit regression tests covering crafted `.takx`, `.takxc`, `.tak` (including 32-bit Win32 wrap checks for `res_len = 0xFFFFFFFF` and `TKST cnt = 0x40000001`), `.wav`/RF64, `.aiff`, `.w64`, `.caf`, `.flac`, and `.qoa` inputs, plus failure-path file cleanup guards;
  - `tests/conformance/` malformed vectors (`111` invalid vectors covering `R8.1`–`R8.96`) asserting exit code `1` and expected error diagnostics;
  - `tests/test_sanitizers.py` structured header/length mutations, truncation cuts, and CRC-recomputed bit-flip mutations across `.takx`, `.takxc`, `.tak`, `.takc`, `.wav`, RF64, `.w64`, `.aiff`, `.caf`, `.au`, `.flac`, and `.qoa`;
  - Seven libFuzzer targets under `tests/fuzz/` (`fuzz_takx_decode`, `fuzz_takxc_decode`, `fuzz_tak_decode`, `fuzz_io_containers`, `fuzz_tags`, `fuzz_takx_encode`, `fuzz_takx_c_decode`) with `109` committed regression, container, and concatenated `.takx`+`.takxc` hybrid-pair seeds, CRC-repairing `LLVMFuzzerCustomMutator` on `fuzz_takx_decode` and `fuzz_takxc_decode`, `-fsanitize=fuzzer-no-link` library instrumentation, and portable CTest corpus replay.

## Supported Versions

Security fixes are applied to the latest release on the `main` branch (`2.2.2`; versions `<= 2.1.1` are affected by the parser defects listed under `Security` in `CHANGELOG.md`, and tag `v2.2.0` was left unpublished).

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
