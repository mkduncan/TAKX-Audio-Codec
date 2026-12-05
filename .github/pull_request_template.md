## Summary
Briefly describe what this PR changes and why.

## Checklist
- [ ] Built cleanly with zero warnings (`-Wall -Wextra -Wpedantic` / `/W4`).
- [ ] Ran `ctest --test-dir build -C Release --output-on-failure` (all tests pass).
- [ ] If touching codec, SIMD, or bitstream code: verified bit-exact round-trip and TAK 2.3.3 reference compatibility.
- [ ] If touching parser or container code: ran `tests/test_sanitizers.py` under ASan + UBSan.
- [ ] Preserved all existing `SPDX-License-Identifier` headers and did not relabel LGPL-2.1-or-later files.
- [ ] Updated `README.md`, `CHANGELOG.md`, or `docs/` if user-facing behavior or measured figures changed.
