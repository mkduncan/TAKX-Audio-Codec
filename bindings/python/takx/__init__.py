# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Python ctypes binding for the TAK-X MIT C11 shared library (libtakx / takx.dll)."""

from __future__ import annotations

import ctypes
import ctypes.util
from dataclasses import dataclass
from enum import IntEnum
import os
from pathlib import Path
import sys
from typing import BinaryIO

TAKX_SEEK_SET = 0
TAKX_SEEK_CUR = 1
TAKX_SEEK_END = 2

_READ_FN = ctypes.CFUNCTYPE(ctypes.c_int64, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t)
_SEEK_FN = ctypes.CFUNCTYPE(ctypes.c_int64, ctypes.c_void_p, ctypes.c_int64, ctypes.c_int)
_WRITE_FN = ctypes.CFUNCTYPE(ctypes.c_int64, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t)


class SampleFormat(IntEnum):
    INT8 = 0
    INT16 = 1
    INT24 = 2
    INT32 = 3
    FLOAT32 = 4
    FLOAT64 = 5


class _StreamInfo(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("format_version", ctypes.c_uint8),
        ("sample_format", ctypes.c_uint8),
        ("bits_per_sample", ctypes.c_uint8),
        ("flags", ctypes.c_uint8),
        ("channels", ctypes.c_uint16),
        ("is_lossy", ctypes.c_uint8),
        ("lossy_quality", ctypes.c_uint8),
        ("sample_rate", ctypes.c_uint32),
        ("channel_mask", ctypes.c_uint32),
        ("bytes_per_frame", ctypes.c_uint32),
        ("total_samples", ctypes.c_uint64),
        ("total_frames", ctypes.c_uint64),
        ("has_seek_table", ctypes.c_uint8),
        ("has_md5", ctypes.c_uint8),
        ("has_tags", ctypes.c_uint8),
        ("has_wave_meta", ctypes.c_uint8),
        ("tag_count", ctypes.c_uint32),
        ("md5", ctypes.c_uint8 * 16),
    ]


class _DecoderCallbacks(ctypes.Structure):
    _fields_ = [
        ("read", _READ_FN),
        ("seek", _SEEK_FN),
        ("user_data", ctypes.c_void_p),
    ]


class _DecoderOptions(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("verify_md5", ctypes.c_int),
    ]


class _EncoderCallbacks(ctypes.Structure):
    _fields_ = [
        ("write", _WRITE_FN),
        ("seek", _SEEK_FN),
        ("user_data", ctypes.c_void_p),
    ]


class _EncoderConfig(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("sample_format", ctypes.c_int),
        ("channels", ctypes.c_uint16),
        ("sample_rate", ctypes.c_uint32),
        ("channel_mask", ctypes.c_uint32),
        ("total_samples", ctypes.c_uint64),
        ("preset", ctypes.c_int),
        ("extra_search", ctypes.c_int),
        ("max_compression", ctypes.c_int),
        ("threads", ctypes.c_int),
        ("write_seek_table", ctypes.c_int),
        ("write_md5", ctypes.c_int),
        ("enable_adaptive_frames", ctypes.c_int),
        ("wave_head", ctypes.c_void_p),
        ("wave_head_size", ctypes.c_size_t),
        ("wave_tail", ctypes.c_void_p),
        ("wave_tail_size", ctypes.c_size_t),
    ]


class _TagEntry(ctypes.Structure):
    _fields_ = [
        ("key", ctypes.c_char_p),
        ("value", ctypes.c_char_p),
    ]


class _TagSized(ctypes.Structure):
    _fields_ = [
        ("key", ctypes.c_char_p),
        ("key_len", ctypes.c_size_t),
        ("value", ctypes.c_char_p),
        ("value_len", ctypes.c_size_t),
    ]


def _sized_tag(lib: ctypes.CDLL, key: str, value: str) -> _TagSized:
    """The tag for the C functions that take lengths. Older libraries stop at the first NUL, so they cannot get it."""
    k = key.encode("utf-8")
    v = value.encode("utf-8")
    if (b"\0" in k or b"\0" in v) and not hasattr(lib, "takx_rewrite_tags_sized"):
        raise RuntimeError(f"Tag {key!r} has several values, which the loaded libtakx cannot store (requires C API >= 1.3.0)")
    return _TagSized(k, len(k), v, len(v))


@dataclass(frozen=True)
class StreamInfo:
    format_version: int
    sample_format: SampleFormat
    bits_per_sample: int
    flags: int
    channels: int
    is_lossy: bool
    lossy_quality: int
    sample_rate: int
    channel_mask: int
    bytes_per_frame: int
    total_samples: int
    total_frames: int
    has_seek_table: bool
    has_md5: bool
    has_tags: bool
    has_wave_meta: bool
    tag_count: int
    md5: bytes


class TakxError(RuntimeError):
    def __init__(self, status: int, message: str) -> None:
        super().__init__(f"TAK-X error {status}: {message}")
        self.status = status


_DEFAULT_LIB: ctypes.CDLL | None = None


def _configure_lib(lib: ctypes.CDLL) -> ctypes.CDLL:
    lib.takx_c_api_version.argtypes = []
    lib.takx_c_api_version.restype = ctypes.c_uint32
    lib.takx_library_version_string.argtypes = []
    lib.takx_library_version_string.restype = ctypes.c_char_p
    lib.takx_status_string.argtypes = [ctypes.c_int]
    lib.takx_status_string.restype = ctypes.c_char_p
    lib.takx_sample_format_bits.argtypes = [ctypes.c_int]
    lib.takx_sample_format_bits.restype = ctypes.c_uint32

    lib.takx_decoder_options_init.argtypes = [ctypes.POINTER(_DecoderOptions)]
    lib.takx_decoder_options_init.restype = None
    lib.takx_decoder_open.argtypes = [
        ctypes.POINTER(_DecoderCallbacks),
        ctypes.POINTER(_DecoderOptions),
        ctypes.POINTER(ctypes.c_void_p),
    ]
    lib.takx_decoder_open.restype = ctypes.c_int
    lib.takx_decoder_get_info.argtypes = [ctypes.c_void_p, ctypes.POINTER(_StreamInfo)]
    lib.takx_decoder_get_info.restype = ctypes.c_int
    lib.takx_decoder_get_tag_count.argtypes = [ctypes.c_void_p]
    lib.takx_decoder_get_tag_count.restype = ctypes.c_size_t
    lib.takx_decoder_get_tag.argtypes = [
        ctypes.c_void_p,
        ctypes.c_size_t,
        ctypes.POINTER(ctypes.c_char_p),
        ctypes.POINTER(ctypes.c_size_t),
        ctypes.POINTER(ctypes.c_char_p),
        ctypes.POINTER(ctypes.c_size_t),
    ]
    lib.takx_decoder_get_tag.restype = ctypes.c_int
    lib.takx_decoder_read_frames.argtypes = [
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.c_size_t,
        ctypes.POINTER(ctypes.c_size_t),
    ]
    lib.takx_decoder_read_frames.restype = ctypes.c_int
    lib.takx_decoder_seek.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
    lib.takx_decoder_seek.restype = ctypes.c_int
    lib.takx_decoder_close.argtypes = [ctypes.c_void_p]
    lib.takx_decoder_close.restype = None

    lib.takx_encoder_config_init.argtypes = [ctypes.POINTER(_EncoderConfig)]
    lib.takx_encoder_config_init.restype = None
    lib.takx_encoder_create.argtypes = [
        ctypes.POINTER(_EncoderCallbacks),
        ctypes.POINTER(_EncoderConfig),
        ctypes.POINTER(ctypes.c_void_p),
    ]
    lib.takx_encoder_create.restype = ctypes.c_int
    lib.takx_encoder_add_tag.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p]
    lib.takx_encoder_add_tag.restype = ctypes.c_int
    lib.takx_encoder_write_frames.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t]
    lib.takx_encoder_write_frames.restype = ctypes.c_int
    lib.takx_encoder_finish.argtypes = [ctypes.c_void_p]
    lib.takx_encoder_finish.restype = ctypes.c_int
    lib.takx_encoder_destroy.argtypes = [ctypes.c_void_p]
    lib.takx_encoder_destroy.restype = None

    if hasattr(lib, "takx_decoder_get_trailing_bytes"):
        lib.takx_decoder_get_trailing_bytes.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint64)]
        lib.takx_decoder_get_trailing_bytes.restype = ctypes.c_int
    if hasattr(lib, "takx_rewrite_tags"):
        lib.takx_rewrite_tags.argtypes = [
            ctypes.POINTER(_DecoderCallbacks),
            ctypes.POINTER(_EncoderCallbacks),
            ctypes.POINTER(_TagEntry),
            ctypes.c_size_t,
        ]
        lib.takx_rewrite_tags.restype = ctypes.c_int
    if hasattr(lib, "takx_rewrite_tags_sized"):
        lib.takx_encoder_add_tag_sized.argtypes = [ctypes.c_void_p, ctypes.POINTER(_TagSized)]
        lib.takx_encoder_add_tag_sized.restype = ctypes.c_int
        lib.takx_rewrite_tags_sized.argtypes = [
            ctypes.POINTER(_DecoderCallbacks),
            ctypes.POINTER(_EncoderCallbacks),
            ctypes.POINTER(_TagSized),
            ctypes.c_size_t,
        ]
        lib.takx_rewrite_tags_sized.restype = ctypes.c_int
    return lib


def load_library(path: str | os.PathLike[str] | None = None) -> ctypes.CDLL:
    global _DEFAULT_LIB
    if path is not None:
        return _configure_lib(ctypes.CDLL(os.fspath(path)))
    if _DEFAULT_LIB is not None:
        return _DEFAULT_LIB
    env_path = os.environ.get("TAKX_LIBRARY")
    if env_path:
        _DEFAULT_LIB = _configure_lib(ctypes.CDLL(env_path))
        return _DEFAULT_LIB
    if sys.platform.startswith("win"):
        names = ["takx.dll"]
    elif sys.platform == "darwin":
        names = ["libtakx.1.dylib", "libtakx.dylib"]
    else:
        names = ["libtakx.so.1", "libtakx.so"]
    last_err: OSError | None = None
    bundled_dir = Path(__file__).resolve().parent / "_lib"
    for name in names:
        cand = bundled_dir / name
        if cand.is_file():
            try:
                _DEFAULT_LIB = _configure_lib(ctypes.CDLL(os.fspath(cand)))
                return _DEFAULT_LIB
            except OSError as exc:
                last_err = exc
    search_names = list(names)
    found = ctypes.util.find_library("takx")
    if found:
        search_names.insert(0, found)
    for name in search_names:
        try:
            _DEFAULT_LIB = _configure_lib(ctypes.CDLL(name))
            return _DEFAULT_LIB
        except OSError as exc:
            last_err = exc
    raise OSError(
        f"Could not load TAK-X shared library ({search_names}); set TAKX_LIBRARY or pass library_path="
    ) from last_err


def loaded_library_path() -> str | None:
    lib = _DEFAULT_LIB if _DEFAULT_LIB is not None else load_library()
    return getattr(lib, "_name", None)


def _check(lib: ctypes.CDLL, status: int) -> None:
    if status != 0:
        msg = lib.takx_status_string(status)
        raise TakxError(status, msg.decode("utf-8", errors="replace") if msg else "unknown error")


def c_api_version(lib: ctypes.CDLL | None = None) -> tuple[int, int, int]:
    ll = lib or load_library()
    v = int(ll.takx_c_api_version())
    return ((v >> 16) & 0xFFFF, (v >> 8) & 0xFF, v & 0xFF)


def library_version(lib: ctypes.CDLL | None = None) -> str:
    ll = lib or load_library()
    return ll.takx_library_version_string().decode("utf-8")


def _make_read_cb(stream: BinaryIO) -> _READ_FN:
    def _read(_ud: int | None, dst: int | None, n: int) -> int:
        try:
            data = stream.read(n)
            if not data:
                return 0
            ctypes.memmove(dst, data, len(data))
            return len(data)
        except Exception:
            return -1

    return _READ_FN(_read)


def _make_seek_cb(stream: BinaryIO) -> _SEEK_FN:
    def _seek(_ud: int | None, offset: int, whence: int) -> int:
        try:
            origin = os.SEEK_SET if whence == TAKX_SEEK_SET else (os.SEEK_CUR if whence == TAKX_SEEK_CUR else os.SEEK_END)
            return int(stream.seek(offset, origin))
        except Exception:
            return -1

    return _SEEK_FN(_seek)


def _make_write_cb(stream: BinaryIO) -> _WRITE_FN:
    def _write(_ud: int | None, src: int | None, n: int) -> int:
        try:
            if n == 0:
                return 0
            data = ctypes.string_at(src, n)
            written = stream.write(data)
            return n if written is None else int(written)
        except Exception:
            return -1

    return _WRITE_FN(_write)


class Decoder:
    """Streaming decoder for a .takx file or binary file-like object."""

    def __init__(
        self,
        source: str | os.PathLike[str] | BinaryIO,
        *,
        verify_md5: bool = True,
        seekable: bool = True,
        library_path: str | os.PathLike[str] | None = None,
    ) -> None:
        self._lib = load_library(library_path)
        self._handle = ctypes.c_void_p()
        self._owns_file = isinstance(source, (str, os.PathLike))
        self._file: BinaryIO = open(source, "rb") if self._owns_file else source  # type: ignore[assignment]
        self._read_cb = _make_read_cb(self._file)
        self._seek_cb = _make_seek_cb(self._file) if seekable else ctypes.cast(None, _SEEK_FN)
        self._cbs = _DecoderCallbacks(self._read_cb, self._seek_cb, None)
        opts = _DecoderOptions()
        self._lib.takx_decoder_options_init(ctypes.byref(opts))
        opts.verify_md5 = 1 if verify_md5 else 0
        try:
            _check(self._lib, self._lib.takx_decoder_open(ctypes.byref(self._cbs), ctypes.byref(opts), ctypes.byref(self._handle)))
        except Exception:
            if self._owns_file:
                self._file.close()
            raise

    @property
    def info(self) -> StreamInfo:
        raw = _StreamInfo()
        raw.struct_size = ctypes.sizeof(raw)
        _check(self._lib, self._lib.takx_decoder_get_info(self._handle, ctypes.byref(raw)))
        return StreamInfo(
            format_version=int(raw.format_version),
            sample_format=SampleFormat(int(raw.sample_format)),
            bits_per_sample=int(raw.bits_per_sample),
            flags=int(raw.flags),
            channels=int(raw.channels),
            is_lossy=bool(raw.is_lossy),
            lossy_quality=int(raw.lossy_quality),
            sample_rate=int(raw.sample_rate),
            channel_mask=int(raw.channel_mask),
            bytes_per_frame=int(raw.bytes_per_frame),
            total_samples=int(raw.total_samples),
            total_frames=int(raw.total_frames),
            has_seek_table=bool(raw.has_seek_table),
            has_md5=bool(raw.has_md5),
            has_tags=bool(raw.has_tags),
            has_wave_meta=bool(raw.has_wave_meta),
            tag_count=int(raw.tag_count),
            md5=bytes(raw.md5),
        )

    @property
    def trailing_bytes(self) -> int:
        """Bytes after the end of the stream, which decoding ignores (seekable input, C API >= 1.2.0)."""
        n = ctypes.c_uint64()
        _check(self._lib, self._lib.takx_decoder_get_trailing_bytes(self._handle, ctypes.byref(n)))
        return int(n.value)

    @property
    def tags(self) -> dict[str, str]:
        """All tags. A tag with several values has a NUL (chr(0)) between each two: tags["ARTIST"].split(chr(0))."""
        out: dict[str, str] = {}
        count = int(self._lib.takx_decoder_get_tag_count(self._handle))
        for i in range(count):
            kp = ctypes.c_char_p()
            vp = ctypes.c_char_p()
            kl = ctypes.c_size_t()
            vl = ctypes.c_size_t()
            _check(
                self._lib,
                self._lib.takx_decoder_get_tag(
                    self._handle, i, ctypes.byref(kp), ctypes.byref(kl), ctypes.byref(vp), ctypes.byref(vl)
                ),
            )
            key = ctypes.string_at(kp, kl.value).decode("utf-8")
            val = ctypes.string_at(vp, vl.value).decode("utf-8")
            out[key] = val
        return out

    def read_frames(self, max_frames: int = 8192) -> bytes:
        if max_frames <= 0:
            return b""
        bpf = self.info.bytes_per_frame
        buf = ctypes.create_string_buffer(max_frames * bpf)
        got = ctypes.c_size_t(0)
        _check(self._lib, self._lib.takx_decoder_read_frames(self._handle, buf, max_frames, ctypes.byref(got)))
        return buf.raw[: got.value * bpf]

    def read_all(self, chunk_frames: int = 16384) -> bytes:
        chunks: list[bytes] = []
        while True:
            part = self.read_frames(chunk_frames)
            if not part:
                break
            chunks.append(part)
        return b"".join(chunks)

    def seek(self, sample_index: int) -> None:
        _check(self._lib, self._lib.takx_decoder_seek(self._handle, int(sample_index)))

    def close(self) -> None:
        if getattr(self, "_handle", None) and self._handle.value:
            self._lib.takx_decoder_close(self._handle)
            self._handle = ctypes.c_void_p()
        if getattr(self, "_owns_file", False) and not self._file.closed:
            self._file.close()

    def __enter__(self) -> Decoder:
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()


class Encoder:
    """Streaming lossless encoder to a .takx file or binary file-like object."""

    def __init__(
        self,
        dest: str | os.PathLike[str] | BinaryIO,
        *,
        sample_format: SampleFormat,
        channels: int,
        sample_rate: int,
        channel_mask: int = 0,
        total_samples: int = 0,
        preset: int = 2,
        extra_search: bool = False,
        max_compression: bool = False,
        threads: int = 0,
        write_seek_table: bool = True,
        write_md5: bool = True,
        enable_adaptive_frames: bool = True,
        seekable: bool = True,
        library_path: str | os.PathLike[str] | None = None,
    ) -> None:
        self._lib = load_library(library_path)
        self._handle = ctypes.c_void_p()
        self._bpf = int(channels) * (int(self._lib.takx_sample_format_bits(int(sample_format))) // 8)
        self._owns_file = isinstance(dest, (str, os.PathLike))
        self._file: BinaryIO = open(dest, "wb") if self._owns_file else dest  # type: ignore[assignment]
        self._write_cb = _make_write_cb(self._file)
        self._seek_cb = _make_seek_cb(self._file) if seekable else ctypes.cast(None, _SEEK_FN)
        self._cbs = _EncoderCallbacks(self._write_cb, self._seek_cb, None)
        cfg = _EncoderConfig()
        self._lib.takx_encoder_config_init(ctypes.byref(cfg))
        cfg.sample_format = int(sample_format)
        cfg.channels = int(channels)
        cfg.sample_rate = int(sample_rate)
        cfg.channel_mask = int(channel_mask)
        cfg.total_samples = int(total_samples)
        cfg.preset = int(preset)
        cfg.extra_search = 1 if extra_search else 0
        cfg.max_compression = 1 if max_compression else 0
        cfg.threads = int(threads)
        cfg.write_seek_table = 1 if write_seek_table else 0
        cfg.write_md5 = 1 if write_md5 else 0
        cfg.enable_adaptive_frames = 1 if enable_adaptive_frames else 0
        try:
            _check(self._lib, self._lib.takx_encoder_create(ctypes.byref(self._cbs), ctypes.byref(cfg), ctypes.byref(self._handle)))
        except Exception:
            if self._owns_file:
                self._file.close()
            raise

    def add_tag(self, key: str, value: str) -> None:
        """Sets a tag. Join several values of one key with chr(0)."""
        tag = _sized_tag(self._lib, key, value)
        if hasattr(self._lib, "takx_encoder_add_tag_sized"):
            _check(self._lib, self._lib.takx_encoder_add_tag_sized(self._handle, ctypes.byref(tag)))
        else:
            _check(self._lib, self._lib.takx_encoder_add_tag(self._handle, tag.key, tag.value))

    def write_frames(self, pcm: bytes | bytearray | memoryview) -> None:
        raw = bytes(pcm)
        if not raw:
            return
        if self._bpf <= 0 or len(raw) % self._bpf != 0:
            raise ValueError(f"PCM byte length {len(raw)} is not a multiple of bytes_per_frame {self._bpf}")
        _check(self._lib, self._lib.takx_encoder_write_frames(self._handle, raw, len(raw) // self._bpf))

    def finish(self) -> None:
        _check(self._lib, self._lib.takx_encoder_finish(self._handle))

    def close(self) -> None:
        if getattr(self, "_handle", None) and self._handle.value:
            self._lib.takx_encoder_destroy(self._handle)
            self._handle = ctypes.c_void_p()
        if getattr(self, "_owns_file", False) and not self._file.closed:
            self._file.close()

    def __enter__(self) -> Encoder:
        return self

    def __exit__(self, exc_type: object, *_exc: object) -> None:
        try:
            if exc_type is None and self._handle and self._handle.value:
                self.finish()
        finally:
            self.close()


def decode_file(
    path: str | os.PathLike[str],
    *,
    verify_md5: bool = True,
    library_path: str | os.PathLike[str] | None = None,
) -> tuple[StreamInfo, bytes]:
    with Decoder(Path(path), verify_md5=verify_md5, library_path=library_path) as dec:
        info = dec.info
        pcm = dec.read_all()
        return info, pcm


def rewrite_tags(
    src_path: str | os.PathLike[str],
    dst_path: str | os.PathLike[str],
    tags: dict[str, str],
    *,
    library_path: str | os.PathLike[str] | None = None,
) -> None:
    """Writes `src_path` with `tags` instead of its own to `dst_path`; the audio frames are copied as they are.

    To change one tag, start from Decoder.tags. Join several values of one key with chr(0).
    """
    lib = load_library(library_path)
    if not hasattr(lib, "takx_rewrite_tags"):
        raise RuntimeError("Loaded libtakx does not export takx_rewrite_tags (requires C API >= 1.1.0)")
    if hasattr(lib, "takx_decoder_get_trailing_bytes"):
        trailing = 0
        try:
            with Decoder(Path(src_path), library_path=library_path) as dec:
                trailing = dec.trailing_bytes
        except TakxError:
            pass  # takx_rewrite_tags reports what is wrong with the stream
        if trailing:
            raise TakxError(-3, f"{trailing} byte(s) follow the end of the stream and would be lost")
    sized = [_sized_tag(lib, k, v) for k, v in tags.items()]
    if hasattr(lib, "takx_rewrite_tags_sized"):
        rewrite = lib.takx_rewrite_tags_sized
        arr = (_TagSized * len(sized))(*sized)
    else:
        rewrite = lib.takx_rewrite_tags
        arr = (_TagEntry * len(sized))(*(_TagEntry(t.key, t.value) for t in sized))
    with open(src_path, "rb") as fin, open(dst_path, "wb") as fout:
        rcb = _make_read_cb(fin)
        wcb = _make_write_cb(fout)
        null_seek = ctypes.cast(None, _SEEK_FN)
        icb = _DecoderCallbacks(rcb, null_seek, None)
        ocb = _EncoderCallbacks(wcb, null_seek, None)
        _check(lib, rewrite(ctypes.byref(icb), ctypes.byref(ocb), arr if sized else None, len(sized)))


__all__ = [
    "Decoder",
    "Encoder",
    "SampleFormat",
    "StreamInfo",
    "TakxError",
    "c_api_version",
    "decode_file",
    "library_version",
    "load_library",
    "rewrite_tags",
]
