# TAK-X Python Binding (`ctypes`)

Thin, zero-dependency Python 3 `ctypes` wrapper around the MIT-licensed TAK-X shared library (`libtakx.so.1`, `libtakx.1.dylib`, or `takx.dll`, built with `-DTAKX_BUILD_SHARED=ON`).

## Usage

```python
import takx

# Set TAKX_LIBRARY=/path/to/libtakx.so (or pass library_path=...) if not on the loader search path.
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

# Rewrite tags without re-encoding audio frames (requires C API >= 1.1.0):
takx.rewrite_tags("output.takx", "retagged.takx", {"TITLE": "Updated"})
```

## Running the test

```bash
TAKC_BIN=/path/to/takc TAKX_LIBRARY=/path/to/libtakx.so python3 bindings/python/test_takx_python.py
```
