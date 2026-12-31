# TAK-X Python Binding (`ctypes`)

Thin, zero-dependency Python 3 `ctypes` wrapper around the MIT-licensed TAK-X shared library (`libtakx.so.1`, `libtakx.1.dylib`, or `takx.dll`, built with `-DTAKX_BUILD_SHARED=ON`).

## Installing a Wheel

Prebuilt platform wheels bundling the MIT-licensed shared library (`takx/_lib/`) are built for GitHub Releases starting with `v2.12.0` (not published to PyPI; not attached to `v2.11.1` or earlier):

```bash
pip install takx-<version>-py3-none-manylinux_2_28_x86_64.whl   # or manylinux_2_28_aarch64 / win_amd64 / macosx_14_0_arm64
```

## Usage

```python
import takx

# Bundled wheel libraries under takx/_lib/ load automatically with no extra env vars.
# For standalone source checkouts, set TAKX_LIBRARY=/path/to/libtakx.so or pass library_path=.
info, pcm = takx.decode_file("input.takx")

with takx.Decoder("input.takx") as dec:
    print(dec.info, dec.tags)
    dec.seek(44100)
    tail = dec.read_all()

with takx.Encoder(
    "output.takx",
    sample_format=info.sample_format,
    channels=info.channels,
    sample_rate=info.sample_rate,
    total_samples=info.total_samples,
    preset=2,
) as enc:
    enc.add_tag("TITLE", "Example")
    enc.write_frames(pcm)

# Change a tag without re-encoding audio frames (requires C API >= 1.1.0). The new file gets exactly the tags that
# you pass, so start from those it has:
with takx.Decoder("output.takx") as dec:
    tags = dec.tags
tags["TITLE"] = "Updated"
takx.rewrite_tags("output.takx", "retagged.takx", tags)
```

A tag with several values, such as two artists, has a NUL between each two: `tags["ARTIST"].split(chr(0))` gives them,
and `tags["ARTIST"] = chr(0).join(["One", "Two"])` sets them (C API >= 1.3.0; 2.18.0 and older kept only the first
value when they wrote tags).

Bytes after the end of the stream, such as a second stream, are not decoded. `Decoder.trailing_bytes` tells how many
there are, and `rewrite_tags` raises an error instead of leaving them out (both need C API >= 1.2.0).

## Running the test

```bash
# Source checkout / CTest mode:
TAKC_BIN=/path/to/takc TAKX_LIBRARY=/path/to/libtakx.so python3 bindings/python/test_takx_python.py

# Clean virtualenv wheel mode (verifies bundled library loads with TAKX_LIBRARY unset):
TAKC_BIN=/path/to/takc python3 bindings/python/test_takx_python.py --from-wheel
```
