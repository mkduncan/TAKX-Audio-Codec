#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 mkduncan
"""Deterministic public-corpus compression benchmark runner for TAKX Audio Codec.

Downloads a pinned CC0 / Public Domain Mark corpus manifest (or validates
cached files), verifies SHA-256 checksums on every downloaded source FLAC and
canonical 30-second WAV excerpt, encodes/decodes across TAK-X and pinned
reference comparison codecs, asserts bit-exact decoded PCM on every lossless
output, writes deterministic byte-count JSON (no timestamps/timings/host info),
and renders or updates Markdown tables.
"""

from __future__ import annotations

import argparse
import difflib
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_MANIFEST = ROOT / "tools" / "public_corpus.json"
HEX64_RE = re.compile(r"^[0-9a-f]{64}$")
WORK_RE = re.compile(
    r"Encode work: (\d+) MACs \(lpc=(\d+), polish=(\d+), nlms=(\d+), decorr=(\d+)\) \| "
    r"candidates: (\d+) \(lpc=(\d+), polish=(\d+), nlms=(\d+), rans=(\d+)\)"
    r"(?: \| plan: (\d+) ops \((\d+) calls\))?"
)
WORK_KEYS = (
    "macs",
    "lpc_macs",
    "polish_macs",
    "nlms_macs",
    "decorr_macs",
    "candidates",
    "lpc_candidates",
    "polish_candidates",
    "nlms_candidates",
    "rans_candidates",
    "rans_plan_ops",
    "rans_plan_calls",
)
ALLOWED_LICENSES = ("CC0-1.0", "Public Domain Mark 1.0", "Public Domain (PD-USGov-NASA)")
TAKX_LADDER = ("takx_p0", "takx_p1", "takx_p2", "takx_p3", "takx_p4", "takx_p4m")
P4M_NO_LOSS_COMPETITORS = ("mac_c4000", "mac_c5000", "compat_p2", "compat_p4m")
KSDATAFORMAT_SUBTYPE_PCM = b"\x01\x00\x00\x00\x00\x00\x10\x00\x80\x00\x00\xaa\x00\x38\x9b\x71"
KSDATAFORMAT_SUBTYPE_IEEE_FLOAT = b"\x03\x00\x00\x00\x00\x00\x10\x00\x80\x00\x00\xaa\x00\x38\x9b\x71"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            blk = f.read(262144)
            if not blk:
                break
            h.update(blk)
    return h.hexdigest()


def canonical_wav_bytes(
    pcm: bytes,
    sr: int,
    ch: int,
    bps: int,
    sample_format: str = "pcm",
    channel_mask: int = 0,
) -> bytes:
    ba = ch * (bps // 8)
    br = sr * ba
    dlen = len(pcm)
    pad = b"\x00" if (dlen & 1) else b""
    if ch <= 2:
        wfmt = 3 if sample_format == "float32" else 1
        riff_sz = 4 + (8 + 16) + (8 + dlen + len(pad))
        hdr = struct.pack(
            "<4sI4s4sIHHIIHH4sI",
            b"RIFF",
            riff_sz,
            b"WAVE",
            b"fmt ",
            16,
            wfmt,
            ch,
            sr,
            br,
            ba,
            bps,
            b"data",
            dlen,
        )
        return hdr + pcm + pad

    mask = channel_mask or (0x3F if ch == 6 else 0)
    subguid = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT if sample_format == "float32" else KSDATAFORMAT_SUBTYPE_PCM
    riff_sz = 4 + (8 + 40) + (8 + dlen + len(pad))
    hdr = struct.pack(
        "<4sI4s4sIHHIIHHHHI16s4sI",
        b"RIFF",
        riff_sz,
        b"WAVE",
        b"fmt ",
        40,
        0xFFFE,
        ch,
        sr,
        br,
        ba,
        bps,
        22,
        bps,
        mask,
        subguid,
        b"data",
        dlen,
    )
    return hdr + pcm + pad


def extract_wav_pcm(path: Path) -> tuple[int, int, int, str, bytes]:
    raw = path.read_bytes()
    if len(raw) < 12 or raw[:4] not in (b"RIFF", b"RF64") or raw[8:12] != b"WAVE":
        raise ValueError(f"Invalid WAV container: {path}")
    pos = 12
    ds64_data_sz: int | None = None
    channels = 0
    sr = 0
    bps = 0
    sample_format = "pcm"
    pcm = b""
    found_data = False
    while pos + 8 <= len(raw):
        cid = raw[pos : pos + 4]
        csz = struct.unpack_from("<I", raw, pos + 4)[0]
        pos += 8
        if cid == b"ds64" and csz >= 16:
            ds64_data_sz = struct.unpack_from("<Q", raw, pos + 8)[0]
        elif cid == b"fmt " and csz >= 16:
            ftag, channels, sr, _br, _ba, bps = struct.unpack_from("<HHIIHH", raw, pos)
            if ftag == 3:
                sample_format = "float32"
            elif ftag == 0xFFFE and csz >= 40:
                subtag = struct.unpack_from("<H", raw, pos + 24)[0]
                sample_format = "float32" if subtag == 3 else "pcm"
            else:
                sample_format = "pcm"
        elif cid == b"data":
            actual_sz = ds64_data_sz if (csz == 0xFFFFFFFF and ds64_data_sz is not None) else csz
            if pos + actual_sz > len(raw):
                raise ValueError(f"Truncated WAV data chunk in {path}")
            pcm = raw[pos : pos + actual_sz]
            found_data = True
            break
        pos += csz + (csz & 1)
    if not found_data or channels == 0 or sr == 0 or bps == 0:
        raise ValueError(f"Incomplete WAV chunks in {path}")
    return sr, channels, bps, sample_format, pcm


def load_manifest(path: Path) -> tuple[dict, str]:
    raw = path.read_bytes()
    return json.loads(raw.decode("utf-8")), hashlib.sha256(raw).hexdigest()


def validate_manifest(doc: dict) -> None:
    sv = doc.get("schema_version")
    if sv not in (1, 2):
        raise ValueError("manifest schema_version must equal 1 or 2")
    tracks = doc.get("tracks")
    if not isinstance(tracks, list) or not tracks:
        raise ValueError("manifest tracks must be a non-empty list")

    sum_pcm = 0
    sum_dur = 0.0
    seen_ids: set[str] = set()
    for t in tracks:
        tid = t.get("id", "")
        if not tid or tid in seen_ids:
            raise ValueError(f"duplicate or empty track id: {tid!r}")
        seen_ids.add(tid)

        lic = t.get("license", "")
        lic_url = t.get("license_url", "")
        if lic not in ALLOWED_LICENSES:
            raise ValueError(f"{tid}: license {lic!r} must be in {ALLOWED_LICENSES}")
        if not str(lic_url).startswith("http"):
            raise ValueError(f"{tid}: missing license_url")
        if not str(t.get("source_url", "")).startswith("https://"):
            raise ValueError(f"{tid}: source_url must be HTTPS")

        sr = int(t["sample_rate"])
        ch = int(t["channels"])
        bps = int(t["bits_per_sample"])
        sfmt = t.get("sample_format", "pcm")
        src_fmt = t.get("source_format", "flac")
        dur_s = int(t["duration_s"])
        start_s = int(t["start_s"])
        start_fr = int(t["start_frame"])
        n_fr = int(t["n_frames"])
        pcm_b = int(t["pcm_bytes"])
        wav_b = int(t["excerpt_wav_bytes"])

        if sv == 1:
            if bps not in (16, 24) or ch < 1 or sr <= 0:
                raise ValueError(f"{tid}: invalid format {sr}/{ch}/{bps}")
            hdr_len = 44
        else:
            if not t.get("category"):
                raise ValueError(f"{tid}: v2 track missing category")
            if t.get("category") != "Classical (v1)":
                if not str(t.get("source_page_url", "")).startswith("https://"):
                    raise ValueError(f"{tid}: source_page_url must be HTTPS")
                if not isinstance(t.get("license_page_statement"), str) or not t["license_page_statement"].strip():
                    raise ValueError(f"{tid}: missing license_page_statement")
                if not re.match(r"^\d{4}-\d{2}-\d{2}$", str(t.get("license_checked_date", ""))):
                    raise ValueError(f"{tid}: invalid license_checked_date")
            if src_fmt not in ("flac", "wav"):
                raise ValueError(f"{tid}: unsupported source_format {src_fmt!r}")
            if sfmt not in ("pcm", "float32") or ch not in (1, 2, 6) or sr <= 0:
                raise ValueError(f"{tid}: invalid v2 format {sr}/{ch}/{bps}/{sfmt}")
            if (sfmt == "float32" and bps != 32) or (sfmt == "pcm" and bps not in (8, 16, 24)):
                raise ValueError(f"{tid}: incompatible sample_format {sfmt!r} and bps={bps}")
            hdr_len = 68 if ch > 2 else 44

        if start_fr != start_s * sr:
            raise ValueError(f"{tid}: start_frame {start_fr} != start_s*sr ({start_s * sr})")
        if n_fr != dur_s * sr:
            raise ValueError(f"{tid}: n_frames {n_fr} != duration_s*sr ({dur_s * sr})")
        exp_pcm = n_fr * ch * (bps // 8)
        if pcm_b != exp_pcm:
            raise ValueError(f"{tid}: pcm_bytes {pcm_b} != {exp_pcm}")
        if wav_b != pcm_b + hdr_len:
            raise ValueError(f"{tid}: excerpt_wav_bytes {wav_b} != {pcm_b + hdr_len}")

        for key in ("source_sha256", "excerpt_wav_sha256"):
            val = str(t.get(key, ""))
            if not HEX64_RE.match(val):
                raise ValueError(f"{tid}: invalid {key}: {val!r}")

        sum_pcm += pcm_b
        sum_dur += float(dur_s)

    if int(doc["total_pcm_bytes"]) != sum_pcm:
        raise ValueError(f"total_pcm_bytes {doc['total_pcm_bytes']} != sum {sum_pcm}")
    if abs(float(doc["total_duration_s"]) - sum_dur) > 1e-9:
        raise ValueError(f"total_duration_s {doc['total_duration_s']} != sum {sum_dur}")

    tools = doc.get("comparison_tools", {})
    if not isinstance(tools, dict) or not tools:
        raise ValueError("manifest comparison_tools must be a non-empty object")
    for k, meta in tools.items():
        if not meta.get("version") or not meta.get("license"):
            raise ValueError(f"comparison_tools[{k}] missing version or license")
        if not HEX64_RE.match(str(meta.get("archive_sha256", ""))):
            raise ValueError(f"comparison_tools[{k}] invalid archive_sha256")
        if "exe_sha256" in meta and not HEX64_RE.match(str(meta["exe_sha256"])):
            raise ValueError(f"comparison_tools[{k}] invalid exe_sha256")


def download_with_retry(url: str, dest: Path, expected_sha256: str) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    if dest.is_file():
        actual = sha256_file(dest)
        if actual == expected_sha256:
            return
        print(f"[cache] checksum mismatch for {dest.name} ({actual} != {expected_sha256}); re-downloading")
        dest.unlink()

    last_err: Exception | None = None
    for attempt in range(1, 4):
        tmp = dest.with_suffix(dest.suffix + ".part")
        try:
            req = urllib.request.Request(url, headers={"User-Agent": "TAKX-Public-Benchmark/1.0"})
            with urllib.request.urlopen(req, timeout=180) as resp, tmp.open("wb") as out_f:
                while True:
                    chunk = resp.read(262144)
                    if not chunk:
                        break
                    out_f.write(chunk)
            actual = sha256_file(tmp)
            if actual != expected_sha256:
                raise RuntimeError(f"Downloaded SHA-256 mismatch for {url}: {actual} != {expected_sha256}")
            tmp.replace(dest)
            return
        except Exception as exc:
            last_err = exc
            tmp.unlink(missing_ok=True)
            if attempt < 3:
                time.sleep(2 * attempt)
    raise RuntimeError(f"Failed downloading {url} after 3 attempts: {last_err}")


def prepare_excerpts(manifest: dict, cache_dir: Path, work_dir: Path, flac_bin: str | None) -> list[dict]:
    src_dir = cache_dir / "sources"
    wav_dir = work_dir / "excerpts"
    wav_dir.mkdir(parents=True, exist_ok=True)

    prepared: list[dict] = []
    for t in manifest["tracks"]:
        tid = t["id"]
        src_fmt = t.get("source_format", "flac")
        sfmt_exp = t.get("sample_format", "pcm")
        ch_mask = int(t.get("channel_mask", 0))
        src_file = src_dir / f"{tid}.{src_fmt}"
        download_with_retry(t["source_url"], src_file, t["source_sha256"])

        if src_fmt == "wav":
            sr, ch, bps, sfmt, full_pcm = extract_wav_pcm(src_file)
        else:
            full_wav = work_dir / f"{tid}_full.wav"
            if flac_bin:
                run_checked([flac_bin, "-d", "-f", "-s", "-o", str(full_wav), str(src_file)])
            else:
                pcm_codec = {8: "pcm_u8", 16: "pcm_s16le", 24: "pcm_s24le"}[int(t["bits_per_sample"])]
                run_checked(["ffmpeg", "-nostdin", "-y", "-v", "error", "-threads", "1", "-i", str(src_file), "-c:a", pcm_codec, str(full_wav)])

            sr, ch, bps, sfmt, full_pcm = extract_wav_pcm(full_wav)
            full_wav.unlink(missing_ok=True)

        if (sr, ch, bps, sfmt) != (int(t["sample_rate"]), int(t["channels"]), int(t["bits_per_sample"]), sfmt_exp):
            raise RuntimeError(
                f"{tid}: decoded format {(sr, ch, bps, sfmt)} != expected "
                f"{(t['sample_rate'], t['channels'], t['bits_per_sample'], sfmt_exp)}"
            )

        frame_bytes = ch * (bps // 8)
        s0 = int(t["start_frame"])
        n_fr = int(t["n_frames"])
        lo = s0 * frame_bytes
        hi = (s0 + n_fr) * frame_bytes
        if hi > len(full_pcm):
            raise RuntimeError(f"{tid}: slice [{lo}:{hi}] exceeds decoded PCM length {len(full_pcm)}")
        pcm_slice = full_pcm[lo:hi]
        if len(pcm_slice) != int(t["pcm_bytes"]):
            raise RuntimeError(f"{tid}: slice bytes {len(pcm_slice)} != {t['pcm_bytes']}")

        wav_bytes = canonical_wav_bytes(pcm_slice, sr, ch, bps, sample_format=sfmt, channel_mask=ch_mask)
        wav_sha = hashlib.sha256(wav_bytes).hexdigest()
        if wav_sha != t["excerpt_wav_sha256"]:
            raise RuntimeError(
                f"{tid}: excerpt WAV SHA-256 {wav_sha} != pinned {t['excerpt_wav_sha256']}"
            )
        wav_path = wav_dir / f"{tid}.wav"
        wav_path.write_bytes(wav_bytes)
        prepared.append({**t, "sample_format": sfmt, "wav_path": wav_path, "pcm": pcm_slice})
    return prepared


def run_checked(cmd: list[str], env: dict[str, str] | None = None) -> str:
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    if proc.returncode != 0:
        out = (proc.stderr or proc.stdout).decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"Command failed ({proc.returncode}): {' '.join(cmd)}\n{out[:500]}")
    return proc.stdout.decode("utf-8", errors="replace")


def wine_path(path: Path) -> str:
    if os.name == "nt":
        return str(path)
    out = subprocess.check_output(["winepath", "-w", str(path)], text=True).strip()
    return out


def wine_prefix_cmd(exe: Path) -> list[str]:
    return [str(exe)] if os.name == "nt" else ["wine", str(exe)]


def build_specs(args: argparse.Namespace) -> list[dict]:
    specs: list[dict] = []

    if args.takc:
        takc = str(Path(args.takc).resolve())
        for flag, label in [
            ("-p4m", "TAK-X v2.1 `-p4m`"),
            ("-p4", "TAK-X v2.1 `-p4`"),
            ("-p3", "TAK-X v2.1 `-p3`"),
            ("-p2", "TAK-X v2.1 `-p2`"),
            ("-p1", "TAK-X v2.1 `-p1`"),
            ("-p0", "TAK-X v2.1 `-p0`"),
        ]:
            key = f"takx_{flag[1:]}"
            specs.append({
                "key": key,
                "codec": label,
                "tool_id": None,
                "cli": f"takc -e -x {flag}",
                "ext": ".takx",
                "enc": lambda i, o, fl=flag, b=takc: ([b, "-e", "-x", fl, "-overwrite", str(i), str(o)], None),
                "dec": lambda i, o, b=takc: ([b, "-d", "-overwrite", "-q", str(i), str(o)], None),
            })

        for flag, label in [
            ("-p4m", "TAKX (TAK 2.3.3 mode) `-p4m`"),
            ("-p2", "TAKX (TAK 2.3.3 mode) `-p2`"),
        ]:
            key = f"compat_{flag[1:]}"
            specs.append({
                "key": key,
                "codec": label,
                "tool_id": None,
                "cli": f"takc -e -tak {flag} -md5",
                "ext": ".tak",
                "enc": lambda i, o, fl=flag, b=takc: ([b, "-e", "-tak", fl, "-md5", "-overwrite", "-q", str(i), str(o)], None),
                "dec": lambda i, o, b=takc: ([b, "-d", "-overwrite", "-q", str(i), str(o)], None),
            })

    if args.ref_takc:
        ref_exe = Path(args.ref_takc).resolve()
        wine_env = {**os.environ, "WINEDEBUG": "-all"}
        pref = wine_prefix_cmd(ref_exe)
        for flag, label in [
            ("-p4m", "Reference TAK 2.3.3 `-p4m`"),
            ("-p2", "Reference TAK 2.3.3 `-p2`"),
        ]:
            specs.append({
                "key": f"ref_{flag[1:]}",
                "codec": label,
                "tool_id": "tak233",
                "cli": f"Takc.exe -e {flag}",
                "ext": ".tak",
                "enc": lambda i, o, fl=flag, p=pref, e=wine_env: (p + ["-e", fl, "-overwrite", "-silent", wine_path(i), wine_path(o)], e),
                "dec": lambda i, o, p=pref, e=wine_env: (p + ["-d", "-overwrite", "-silent", wine_path(i), wine_path(o)], e),
            })

    if args.flac:
        flac_bin = str(Path(args.flac).resolve())
        specs.append({
            "key": "flac_8",
            "codec": "FLAC 1.5.0 `-8`",
            "tool_id": "flac",
            "cli": "flac -8 --no-padding --verify",
            "ext": ".flac",
            "enc": lambda i, o, b=flac_bin: ([b, "-f", "-s", "-8", "--no-padding", "--verify", "-o", str(o), str(i)], None),
            "dec": lambda i, o, b=flac_bin: ([b, "-d", "-f", "-s", "-o", str(o), str(i)], None),
        })
        specs.append({
            "key": "flac_8pe",
            "codec": "FLAC 1.5.0 `-8pe`",
            "tool_id": "flac",
            "cli": "flac -8 -p -e --no-padding --verify",
            "ext": ".flac",
            "enc": lambda i, o, b=flac_bin: ([b, "-f", "-s", "-8", "-p", "-e", "--no-padding", "--verify", "-o", str(o), str(i)], None),
            "dec": lambda i, o, b=flac_bin: ([b, "-d", "-f", "-s", "-o", str(o), str(i)], None),
        })

    if args.wavpack and args.wvunpack:
        wv_bin = str(Path(args.wavpack).resolve())
        wvu_bin = str(Path(args.wvunpack).resolve())
        for flag, key, label in [
            ("-hh", "wavpack_hh", "WavPack 5.9.0 `-hh`"),
            ("-hhx4", "wavpack_hhx4", "WavPack 5.9.0 `-hhx4`"),
        ]:
            specs.append({
                "key": key,
                "codec": label,
                "tool_id": "wavpack",
                "cli": f"wavpack {flag} --no-threads",
                "ext": ".wv",
                "enc": lambda i, o, fl=flag, b=wv_bin: ([b, fl, "--no-threads", "-q", "-y", str(i), "-o", str(o)], None),
                "dec": lambda i, o, b=wvu_bin: ([b, "-q", "-y", str(i), "-o", str(o)], None),
            })

    if args.mac:
        mac_bin = str(Path(args.mac).resolve())
        mac_env = dict(os.environ)
        mac_dir = str(Path(args.mac).resolve().parent)
        lib_dir = str(Path(args.mac).resolve().parent.parent / "lib")
        mac_env["LD_LIBRARY_PATH"] = os.pathsep.join(
            [p for p in (mac_dir, lib_dir, mac_env.get("LD_LIBRARY_PATH", "")) if p]
        )
        for flag, key, label in [
            ("-c4000", "mac_c4000", "Monkey's Audio 13.51 Extra High (`-c4000`)"),
            ("-c5000", "mac_c5000", "Monkey's Audio 13.51 Insane (`-c5000`)"),
        ]:
            specs.append({
                "key": key,
                "codec": label,
                "tool_id": "mac",
                "cli": f"mac {flag} -threads=1",
                "ext": ".ape",
                "enc": lambda i, o, fl=flag, b=mac_bin, e=mac_env: ([b, str(i), str(o), fl, "-threads=1"], e),
                "dec": lambda i, o, b=mac_bin, e=mac_env: ([b, str(i), str(o), "-d", "-threads=1"], e),
            })

    if args.ofr:
        ofr_p = Path(args.ofr).resolve()
        ofr_bin = str(ofr_p)
        ofr_env = dict(os.environ)
        sdk_lib = ofr_p.parent / "SDK" / "Library"
        ofr_env["LD_LIBRARY_PATH"] = os.pathsep.join(
            [str(ofr_p.parent), str(sdk_lib), ofr_env.get("LD_LIBRARY_PATH", "")]
        ).rstrip(os.pathsep)
        for preset, key, label in [
            ("4", "ofr_p4", "OptimFROG 5.100 `--preset 4`"),
            ("10", "ofr_p10", "OptimFROG 5.100 `--preset 10`"),
        ]:
            specs.append({
                "key": key,
                "codec": label,
                "tool_id": "ofr",
                "cli": f"ofr --encode --preset {preset}",
                "ext": ".ofr",
                "enc": lambda i, o, pr=preset, b=ofr_bin, e=ofr_env: ([b, "--encode", "--preset", pr, "--overwrite", "--silent", "--output", str(o), str(i)], e),
                "dec": lambda i, o, b=ofr_bin, e=ofr_env: ([b, "--decode", "--overwrite", "--silent", "--output", str(o), str(i)], e),
            })

    if args.halac:
        hal_p = Path(args.halac).resolve()
        wine_env = {**os.environ, "WINEDEBUG": "-all"}
        pref = wine_prefix_cmd(hal_p)
        for lvl, key, label in [
            ("-0", "halac_0", "HALAC 1.9.9 `-0` (fast preset vs `-p0`)"),
            ("-6", "halac_6", "HALAC 1.9.9 `-6`"),
        ]:
            specs.append({
                "key": key,
                "codec": label,
                "tool_id": "halac",
                "cli": f"halac_sse2.exe encode {lvl} -t 1",
                "ext": ".halac",
                "enc": lambda i, o, lv=lvl, p=pref, e=wine_env: (p + ["encode", lv, "-f", "-q", "-t", "1", "-o", wine_path(o), wine_path(i)], e),
                "dec": lambda i, o, p=pref, e=wine_env: (p + ["decode", "-f", "-q", "-t", "1", "-o", wine_path(o), wine_path(i)], e),
            })

    return specs


def filter_specs(specs: list[dict], codec_arg: str) -> list[dict]:
    if codec_arg == "all":
        return specs
    if codec_arg == "takx":
        return [s for s in specs if s["key"].startswith("takx_")]
    wanted = {k.strip() for k in codec_arg.split(",") if k.strip()}
    selected = [s for s in specs if s["key"] in wanted]
    missing = sorted(wanted - {s["key"] for s in selected})
    if missing:
        raise ValueError(f"Requested codec key(s) unavailable or not configured: {', '.join(missing)}")
    return selected


def _run_track(spec: dict, cdir: Path, t: dict, allow_unsupported: bool = False) -> tuple[int | None, dict, dict | None]:
    enc_path = cdir / f"{t['id']}{spec['ext']}"
    dec_path = cdir / f"{t['id']}_dec.wav"
    try:
        cmd_e, env_e = spec["enc"](t["wav_path"], enc_path)
        enc_out = run_checked(cmd_e, env_e)
        cmd_d, env_d = spec["dec"](enc_path, dec_path)
        run_checked(cmd_d, env_d)

        if not enc_path.is_file() or not dec_path.is_file():
            raise RuntimeError(f"Missing output for {spec['key']} / {t['id']}")
        dsr, dch, dbps, dsfmt, dpcm = extract_wav_pcm(dec_path)
        if (dsr, dch, dbps, dsfmt) != (
            int(t["sample_rate"]),
            int(t["channels"]),
            int(t["bits_per_sample"]),
            t.get("sample_format", "pcm"),
        ):
            raise RuntimeError(f"Format mismatch on decode for {spec['key']} / {t['id']}")
        if dpcm != t["pcm"]:
            raise RuntimeError(f"BIT-EXACT VERIFICATION FAILED for {spec['key']} / {t['id']}")

        sz = enc_path.stat().st_size
        track_entry: dict = {"id": t["id"], "bytes": sz}
        tw: dict[str, int] | None = None
        m = WORK_RE.search(enc_out) if spec["key"].startswith("takx_") else None
        if m:
            tw = {k: int(v) for k, v in zip(WORK_KEYS, m.groups()) if v is not None}
            track_entry["work"] = tw
        return sz, track_entry, tw
    except Exception:
        if allow_unsupported and not spec["key"].startswith("takx_"):
            return None, {"id": t["id"], "status": "unsupported", "bytes": None}, None
        raise
    finally:
        enc_path.unlink(missing_ok=True)
        dec_path.unlink(missing_ok=True)


def assemble_benchmark_doc(
    manifest: dict,
    manifest_sha: str,
    rows_input: list[tuple[str, str, str, list[dict]]],
    used_tools: set[str],
) -> dict:
    """Aggregate per-track codec results into the canonical deterministic benchmark JSON document."""
    sv = int(manifest.get("schema_version", 1))
    tracks = manifest["tracks"]
    total_pcm = sum(int(t["pcm_bytes"]) for t in tracks)
    int_pcm = sum(int(t["pcm_bytes"]) for t in tracks if t.get("sample_format", "pcm") == "pcm")
    total_dur = sum(float(t["duration_s"]) for t in tracks)

    rows: list[dict] = []
    for codec, key, cli, per_track in rows_input:
        total_bytes = 0
        row_work: dict[str, int] = {k: 0 for k in WORK_KEYS}
        all_have_work = key.startswith("takx_")
        supported_tracks = 0
        all_supported = True
        for pe in per_track:
            sz = pe.get("bytes")
            if sz is not None:
                total_bytes += int(sz)
                supported_tracks += 1
            else:
                all_supported = False
            tw = pe.get("work")
            if tw is not None:
                for k, v in tw.items():
                    row_work[k] += int(v)
            else:
                all_have_work = False

        if sv == 1:
            row_entry: dict = {
                "codec": codec,
                "key": key,
                "cli": cli,
                "bytes": total_bytes,
                "ratio_pct": round(100.0 * total_bytes / total_pcm, 6),
                "per_track": per_track,
            }
        else:
            int_pairs = [
                (tr, pe)
                for tr, pe in zip(tracks, per_track)
                if tr.get("sample_format", "pcm") == "pcm"
            ]
            all_int_supported = bool(int_pairs) and all(pe.get("bytes") is not None for _tr, pe in int_pairs)
            int_bytes = sum(int(pe["bytes"]) for _tr, pe in int_pairs) if all_int_supported else None
            row_entry = {
                "codec": codec,
                "key": key,
                "cli": cli,
                "supported_tracks": supported_tracks,
                "total_tracks": len(tracks),
                "all_supported": all_supported,
                "bytes": total_bytes if all_supported else None,
                "ratio_pct": round(100.0 * total_bytes / total_pcm, 6) if all_supported else None,
                "int_bytes": int_bytes,
                "int_ratio_pct": round(100.0 * int_bytes / int_pcm, 6) if (all_int_supported and int_pcm > 0) else None,
                "per_track": per_track,
            }
        if all_have_work and tracks:
            row_entry["work"] = row_work
        rows.append(row_entry)

    comp_tools = {
        k: manifest["comparison_tools"][k]
        for k in sorted(used_tools)
        if k in manifest.get("comparison_tools", {})
    }
    manifest_tracks = [{k: v for k, v in t.items()} for t in tracks]

    if sv == 1:
        rows.sort(key=lambda r: (r["bytes"], r["key"]))
        ref_bytes = next((r["bytes"] for r in rows if r["key"] == "ref_p4m"), None)
        flac_bytes = next((r["bytes"] for r in rows if r["key"] == "flac_8"), None)
        ref_pct = (100.0 * ref_bytes / total_pcm) if ref_bytes is not None else None
        flac_pct = (100.0 * flac_bytes / total_pcm) if flac_bytes is not None else None

        for r in rows:
            pct = 100.0 * r["bytes"] / total_pcm
            r["vs_ref_pp"] = round(pct - ref_pct, 6) if ref_pct is not None else None
            r["vs_flac_pp"] = round(pct - flac_pct, 6) if flac_pct is not None else None

        return {
            "schema_version": 1,
            "corpus_name": manifest["corpus_name"],
            "corpus_manifest_sha256": manifest_sha,
            "pcm_bytes": total_pcm,
            "total_duration_s": round(total_dur, 6),
            "tracks": manifest_tracks,
            "comparison_tools": comp_tools,
            "dropped_tools": manifest.get("dropped_tools", []),
            "ref_tak_codec": "Reference TAK 2.3.3 -p4m" if ref_pct is not None else None,
            "flac_codec": "FLAC 1.5.0 -8" if flac_pct is not None else None,
            "verified_bit_exact": True,
            "rows": rows,
        }

    rows.sort(
        key=lambda r: (
            0 if r["all_supported"] else 1,
            int(r["bytes"]) if r["bytes"] is not None else 10**18,
            int(r["int_bytes"]) if r["int_bytes"] is not None else 10**18,
            r["key"],
        )
    )
    return {
        "schema_version": 2,
        "corpus_name": manifest["corpus_name"],
        "corpus_manifest_sha256": manifest_sha,
        "pcm_bytes": total_pcm,
        "int_pcm_bytes": int_pcm,
        "total_duration_s": round(total_dur, 6),
        "tracks": manifest_tracks,
        "comparison_tools": comp_tools,
        "dropped_tools": manifest.get("dropped_tools", []),
        "verified_bit_exact": True,
        "rows": rows,
    }


def merge_shards(manifest: dict, manifest_sha: str, shard_paths: list[Path]) -> dict:
    """Validate and merge sharded benchmark JSON outputs into the canonical document."""
    if not shard_paths:
        raise ValueError("merge_shards requires at least one shard JSON file")
    sv = int(manifest.get("schema_version", 1))
    expected_ids = [t["id"] for t in manifest["tracks"]]
    expected_id_set = set(expected_ids)

    shards = [json.loads(p.read_text(encoding="utf-8")) for p in shard_paths]
    seen_indices: set[int] = set()
    ref_codec_keys: set[str] | None = None
    codec_meta: dict[str, tuple[str, str]] = {}
    codec_per_track: dict[str, dict[str, dict]] = {}
    used_tools: set[str] = set()

    for sp, doc in zip(shard_paths, shards):
        if int(doc.get("schema_version", -1)) != sv:
            raise ValueError(f"{sp}: schema_version {doc.get('schema_version')!r} != {sv}")
        if doc.get("corpus_manifest_sha256") != manifest_sha:
            raise ValueError(f"{sp}: corpus_manifest_sha256 mismatch")
        sh = doc.get("shard")
        if not isinstance(sh, dict):
            raise ValueError(f"{sp}: missing shard metadata")
        s_idx = int(sh.get("index", -1))
        s_cnt = int(sh.get("count", -1))
        if s_cnt != len(shard_paths):
            raise ValueError(f"{sp}: shard.count {s_cnt} != {len(shard_paths)} file(s) provided")
        if s_idx < 0 or s_idx >= s_cnt:
            raise ValueError(f"{sp}: invalid shard index {s_idx} for count {s_cnt}")
        if s_idx in seen_indices:
            raise ValueError(f"{sp}: duplicate shard index {s_idx}")
        seen_indices.add(s_idx)

        used_tools.update(doc.get("used_tools", []))
        rows = doc.get("rows")
        if not isinstance(rows, list) or not rows:
            raise ValueError(f"{sp}: missing or empty rows list")
        cur_keys = {str(r["key"]) for r in rows}
        if ref_codec_keys is None:
            ref_codec_keys = cur_keys
        elif cur_keys != ref_codec_keys:
            raise ValueError(f"{sp}: codec keys {sorted(cur_keys)} != {sorted(ref_codec_keys)}")

        for r in rows:
            key = str(r["key"])
            if key not in codec_meta:
                codec_meta[key] = (str(r["codec"]), str(r["cli"]))
                codec_per_track[key] = {}
            for pe in r.get("per_track", []):
                tid = str(pe["id"])
                if tid not in expected_id_set:
                    raise ValueError(f"{sp}: unexpected track id {tid!r} in codec {key}")
                if tid in codec_per_track[key]:
                    raise ValueError(f"{sp}: duplicate track id {tid!r} in codec {key}")
                codec_per_track[key][tid] = pe

    if seen_indices != set(range(len(shard_paths))):
        raise ValueError(f"shard indices {sorted(seen_indices)} do not cover 0..{len(shard_paths) - 1}")

    rows_input: list[tuple[str, str, str, list[dict]]] = []
    assert ref_codec_keys is not None
    for key in sorted(ref_codec_keys):
        pt_map = codec_per_track[key]
        missing = [tid for tid in expected_ids if tid not in pt_map]
        if missing:
            raise ValueError(f"codec {key} missing track(s) after merge: {missing}")
        codec_label, cli = codec_meta[key]
        ordered = [pt_map[tid] for tid in expected_ids]
        rows_input.append((codec_label, key, cli, ordered))

    return assemble_benchmark_doc(manifest, manifest_sha, rows_input, used_tools)


def run_benchmark(manifest: dict, manifest_sha: str, args: argparse.Namespace) -> dict:
    sv = int(manifest.get("schema_version", 1))
    shard_index = int(getattr(args, "shard_index", 0))
    shard_count = int(getattr(args, "shard_count", 1))
    if shard_count < 1 or shard_index < 0 or shard_index >= shard_count:
        raise ValueError(f"Invalid shard specification: index={shard_index}, count={shard_count}")

    specs = filter_specs(build_specs(args), args.codecs)
    if not specs:
        raise RuntimeError("No codecs selected or configured; pass --takc and/or comparison tool binaries.")

    if shard_count > 1:
        shard_tracks = [t for idx, t in enumerate(manifest["tracks"]) if idx % shard_count == shard_index]
        eff_manifest = {**manifest, "tracks": shard_tracks}
        print(
            f"[bench] shard {shard_index}/{shard_count}: running {len(shard_tracks)}/{len(manifest['tracks'])} tracks",
            file=sys.stderr,
            flush=True,
        )
    else:
        shard_tracks = manifest["tracks"]
        eff_manifest = manifest

    cache_dir = Path(args.cache_dir).resolve()
    with tempfile.TemporaryDirectory(prefix="takx_pub_bench_") as td_s:
        work_dir = Path(td_s)
        tracks = prepare_excerpts(eff_manifest, cache_dir, work_dir, args.flac)
        total_pcm = sum(int(t["pcm_bytes"]) for t in tracks)

        rows_input: list[tuple[str, str, str, list[dict]]] = []
        used_tools: set[str] = set()
        for spec in specs:
            cdir = work_dir / spec["key"]
            cdir.mkdir(parents=True, exist_ok=True)
            total_bytes = 0
            per_track: list[dict] = []
            supported_tracks = 0
            all_supported = True
            allow_unsup = (sv == 2) and (not spec["key"].startswith("takx_"))

            if tracks and spec["tool_id"] in {"flac", "wavpack", "mac", "ofr"}:
                with ThreadPoolExecutor(max_workers=min(len(tracks), os.cpu_count() or 1)) as ex:
                    results = list(ex.map(lambda tr: _run_track(spec, cdir, tr, allow_unsup), tracks))
            else:
                results = [_run_track(spec, cdir, tr, allow_unsup) for tr in tracks]

            for sz, track_entry, _tw in results:
                if sz is not None:
                    total_bytes += sz
                    supported_tracks += 1
                else:
                    all_supported = False
                per_track.append(track_entry)

            if sv == 1 or all_supported:
                pct = (100.0 * total_bytes / total_pcm) if total_pcm > 0 else 0.0
                print(
                    f"[bench] {spec['key']}: {total_bytes} B ({pct:.2f}%)",
                    file=sys.stderr,
                    flush=True,
                )
            else:
                print(
                    f"[bench] {spec['key']}: Unsupported ({supported_tracks}/{len(tracks)} tracks, {total_bytes} B partial)",
                    file=sys.stderr,
                    flush=True,
                )

            if spec["tool_id"]:
                used_tools.add(spec["tool_id"])
            rows_input.append((spec["codec"], spec["key"], spec["cli"], per_track))

    if shard_count > 1:
        return {
            "schema_version": sv,
            "corpus_name": manifest["corpus_name"],
            "corpus_manifest_sha256": manifest_sha,
            "shard": {"index": shard_index, "count": shard_count},
            "used_tools": sorted(used_tools),
            "tracks": [{k: v for k, v in t.items()} for t in shard_tracks],
            "rows": [
                {"codec": codec, "key": key, "cli": cli, "per_track": per_track}
                for codec, key, cli, per_track in rows_input
            ],
        }

    return assemble_benchmark_doc(manifest, manifest_sha, rows_input, used_tools)


def render_v2_table_markdown(doc: dict) -> str:
    cols = [
        ("takx_p2", "TAK-X `-p2`"),
        ("takx_p3", "TAK-X `-p3`"),
        ("takx_p4m", "TAK-X `-p4m`"),
        ("ref_p4m", "Ref TAK `-p4m`"),
        ("flac_8", "FLAC `-8`"),
        ("wavpack_hhx4", "WavPack `-hhx4`"),
        ("mac_c5000", "MAC `-c5000`"),
        ("halac_6", "HALAC `-6`"),
    ]
    row_map = {r["key"]: r for r in doc["rows"] if "key" in r}
    active_cols = [(k, h) for k, h in cols if k in row_map]
    tracks = doc["tracks"]

    def fmt_sr(sr: int) -> str:
        return f"{sr // 1000}k" if sr % 1000 == 0 else f"{sr / 1000:g}k"

    def format_summary(sub_tracks: list[dict]) -> str:
        fmts: list[str] = []
        for t in sub_tracks:
            sfmt = t.get("sample_format", "pcm")
            bps = int(t["bits_per_sample"])
            ch = int(t["channels"])
            sr = int(t["sample_rate"])
            tag = "f32" if sfmt == "float32" else f"{bps}b"
            item = f"{tag}/{ch}ch/{fmt_sr(sr)}"
            if item not in fmts:
                fmts.append(item)
        if len(fmts) <= 2:
            return ", ".join(fmts)
        int_bits = sorted({int(t["bits_per_sample"]) for t in sub_tracks if t.get("sample_format", "pcm") == "pcm"})
        has_float32 = any(t.get("sample_format", "pcm") == "float32" for t in sub_tracks)
        depth_parts = ["/".join(str(b) for b in int_bits) + "b"] if int_bits else []
        if has_float32:
            depth_parts.append("f32")
        depth_s = "+".join(depth_parts)
        chs = sorted({int(t["channels"]) for t in sub_tracks})
        ch_s = "/".join(str(c) for c in chs) + "ch"
        srs = sorted({int(t["sample_rate"]) for t in sub_tracks})
        sr_s = fmt_sr(srs[0]) if srs[0] == srs[-1] else f"{fmt_sr(srs[0])}-{fmt_sr(srs[-1])}"
        return f"{depth_s}, {ch_s}, {sr_s}"

    categories: list[tuple[str, list[dict]]] = []
    seen_cats: dict[str, list[dict]] = {}
    for t in tracks:
        cat = str(t.get("category", t["id"]))
        if cat not in seen_cats:
            seen_cats[cat] = []
            categories.append((cat, seen_cats[cat]))
        seen_cats[cat].append(t)

    header = "| Category | Tracks | PCM Bytes | " + " | ".join(h for _, h in active_cols) + " |"
    align = "| :--- | ---: | ---: | " + " | ".join("---:" for _ in active_cols) + " |"
    lines = [header, align]

    def build_row(label: str, sub_tracks: list[dict], bold_label: bool = False) -> str:
        sub_ids = {t["id"] for t in sub_tracks}
        sub_pcm = sum(int(t["pcm_bytes"]) for t in sub_tracks)
        vals: dict[str, int | None] = {}
        for k, _ in active_cols:
            pt = {p["id"]: p for p in row_map[k]["per_track"]}
            bs = [pt[tid].get("bytes") for tid in sub_ids]
            vals[k] = sum(int(b) for b in bs) if (bs and all(b is not None for b in bs)) else None
        valid_vals = [v for v in vals.values() if v is not None]
        best = min(valid_vals) if valid_vals else None
        cells = []
        for k, _ in active_cols:
            v = vals[k]
            if v is None:
                cells.append("Unsupported")
            else:
                pct = 100.0 * v / sub_pcm
                s = f"`{pct:.2f}%`"
                if best is not None and v == best:
                    s = f"**{s}**"
                cells.append(s)
        lbl = f"**{label}**" if bold_label else label
        return f"| {lbl} | `{len(sub_tracks)}` ({format_summary(sub_tracks)}) | `{sub_pcm:,}` | " + " | ".join(cells) + " |"

    for cat, sub in categories:
        lines.append(build_row(cat, sub))
    int_tracks = [t for t in tracks if t.get("sample_format", "pcm") == "pcm"]
    lines.append(build_row("All Integer Tracks", int_tracks, bold_label=True))
    lines.append(build_row("All v2 Tracks (incl. float32)", tracks, bold_label=True))
    return "\n".join(lines) + "\n"


def render_table_markdown(doc: dict) -> str:
    if int(doc.get("schema_version", 1)) == 2:
        return render_v2_table_markdown(doc)
    pcm_bytes = int(doc["pcm_bytes"])
    rows = doc["rows"]
    ref_row = next((r for r in rows if r["key"] == "ref_p4m"), None)
    flac_row = next((r for r in rows if r["key"] == "flac_8"), None)
    ref_pct = (100.0 * int(ref_row["bytes"]) / pcm_bytes) if ref_row else None
    flac_pct = (100.0 * int(flac_row["bytes"]) / pcm_bytes) if flac_row else None

    lines = [
        "| Codec | Corpus Size (Bytes) | Ratio (% PCM) | vs Ref TAK `-p4m` | vs FLAC `-8` |",
        "| :--- | ---: | ---: | ---: | ---: |",
    ]
    for r in rows:
        b = int(r["bytes"])
        pct = 100.0 * b / pcm_bytes
        if ref_pct is not None:
            dr = pct - ref_pct
            vs_ref = "`0.00 pp`" if abs(dr) < 1e-12 else f"`{dr:+.2f} pp`"
        else:
            vs_ref = "—"
        if flac_pct is not None:
            df = pct - flac_pct
            vs_flac = "`0.00 pp`" if abs(df) < 1e-12 else f"`{df:+.2f} pp`"
        else:
            vs_flac = "—"
        name = r["codec"]
        b_str = f"`{b:,}`"
        pct_str = f"`{pct:.2f}%`"
        if r["key"] == "takx_p4m":
            name = f"**{name}**"
            b_str = f"**`{b:,}`**"
            pct_str = f"**`{pct:.2f}%`**"
            if vs_ref != "—":
                vs_ref = f"**{vs_ref}**"
            if vs_flac != "—":
                vs_flac = f"**{vs_flac}**"
        lines.append(f"| {name} | {b_str} | {pct_str} | {vs_ref} | {vs_flac} |")
    return "\n".join(lines) + "\n"


def update_readme_section(
    readme_path: Path,
    table_md: str,
    start_marker: str = "<!-- PUBLIC_BENCH_TABLE_START -->",
    end_marker: str = "<!-- PUBLIC_BENCH_TABLE_END -->",
) -> bool:
    txt = readme_path.read_text(encoding="utf-8")
    i0 = txt.find(start_marker)
    i1 = txt.find(end_marker)
    if i0 < 0 or i1 < 0 or i1 < i0:
        raise ValueError(f"Markers {start_marker} / {end_marker} not found in {readme_path}")
    updated = txt[: i0 + len(start_marker)] + "\n" + table_md + txt[i1:]
    if updated == txt:
        return False
    readme_path.write_text(updated, encoding="utf-8", newline="\n")
    return True


def check_preset_monotonicity(doc: dict) -> list[str]:
    """Return per-track violation descriptions if any higher TAK-X preset exceeds a lower one."""
    row_map = {r["key"]: r for r in doc.get("rows", []) if "key" in r}
    present = [k for k in TAKX_LADDER if k in row_map]
    if len(present) < 2:
        return []
    pt_maps = {k: {p["id"]: p.get("bytes") for p in row_map[k].get("per_track", [])} for k in present}
    violations: list[str] = []
    for t in doc.get("tracks", []):
        tid = t["id"]
        for lo, hi in zip(present, present[1:]):
            lo_b = pt_maps[lo].get(tid)
            hi_b = pt_maps[hi].get(tid)
            if lo_b is not None and hi_b is None:
                violations.append(f"{tid}: {hi} unsupported while {lo} succeeded ({int(lo_b):,} B)")
            elif lo_b is not None and hi_b is not None and int(hi_b) > int(lo_b):
                violations.append(
                    f"{tid}: {hi} ({int(hi_b):,} B) > {lo} ({int(lo_b):,} B) ({int(hi_b) - int(lo_b):+,} B)"
                )
    return violations


def check_p4m_no_loss(doc: dict, baseline_doc: dict | None = None) -> list[str]:
    """Return violation descriptions if takx_p4m exceeds Monkey's Audio or TAK-compat on any track."""
    tracks = doc.get("tracks", [])
    if not tracks:
        return ["missing or empty tracks list"]
    row_map = {r["key"]: r for r in doc.get("rows", []) if "key" in r}
    base_map = {r["key"]: r for r in (baseline_doc or {}).get("rows", []) if "key" in r}
    p4m_row = row_map.get("takx_p4m")
    if p4m_row is None:
        return ["missing required takx_p4m row"]
    p4m_pt = {p["id"]: p.get("bytes") for p in p4m_row.get("per_track", [])}

    violations: list[str] = []
    comp_pts: dict[str, dict[str, int | None]] = {}
    for ck in P4M_NO_LOSS_COMPETITORS:
        crow = row_map.get(ck)
        if crow is None and baseline_doc is not None:
            crow = base_map.get(ck)
        if crow is None:
            violations.append(f"missing required competitor row: {ck}")
            continue
        comp_pts[ck] = {p["id"]: p.get("bytes") for p in crow.get("per_track", [])}

    for t in tracks:
        tid = t["id"]
        pb = p4m_pt.get(tid)
        if pb is None:
            violations.append(f"{tid}: takx_p4m missing bytes")
            continue
        pbi = int(pb)
        compared = 0
        for ck, cpt in comp_pts.items():
            cb = cpt.get(tid)
            if cb is None:
                continue
            compared += 1
            cbi = int(cb)
            if pbi > cbi:
                violations.append(f"{tid}: takx_p4m ({pbi:,} B) > {ck} ({cbi:,} B) ({pbi - cbi:+,} B)")
        if comp_pts and compared == 0:
            violations.append(f"{tid}: no competitor bytes available to compare against takx_p4m")
    return violations


def run_self_tests() -> int:
    """Self-test benchmark gates against passing and planted-failing inputs."""
    import copy

    def make_fixture() -> dict:
        tracks = [{"id": "t01"}, {"id": "t02"}]
        def mk_row(key: str, b1: int, b2: int | None) -> dict:
            return {"key": key, "per_track": [{"id": "t01", "bytes": b1}, {"id": "t02", "bytes": b2}]}
        return {
            "schema_version": 2,
            "tracks": tracks,
            "rows": [
                mk_row("takx_p0", 1000, 2000),
                mk_row("takx_p1", 900, 1900),
                mk_row("takx_p2", 850, 1850),
                mk_row("takx_p3", 820, 1820),
                mk_row("takx_p4", 810, 1810),
                mk_row("takx_p4m", 800, 1800),
                mk_row("mac_c4000", 810, 1820),
                mk_row("mac_c5000", 800, 1810),
                mk_row("compat_p2", 850, None),
                mk_row("compat_p4m", 805, None),
            ],
        }

    checks: list[tuple[str, bool, str]] = []

    def expect(name: str, cond: bool, detail: str = "") -> None:
        checks.append((name, cond, detail))

    base = make_fixture()
    v = check_preset_monotonicity(base)
    expect("monotonic_pass", not v, str(v))

    inv = copy.deepcopy(base)
    inv["rows"][5]["per_track"][0]["bytes"] = 811
    v = check_preset_monotonicity(inv)
    expect("monotonic_inversion_fail", len(v) == 1 and "t01: takx_p4m" in v[0], str(v))

    unsup = copy.deepcopy(base)
    unsup["rows"][5]["per_track"][1]["bytes"] = None
    v = check_preset_monotonicity(unsup)
    expect("monotonic_unsupported_fail", len(v) == 1 and "unsupported" in v[0], str(v))

    v = check_p4m_no_loss(base)
    expect("p4m_pass_fixture", not v, str(v))

    for ck in ("mac_c5000", "mac_c4000", "compat_p4m"):
        bad = copy.deepcopy(base)
        comp_row = next(r for r in bad["rows"] if r["key"] == ck)
        p4m_row = next(r for r in bad["rows"] if r["key"] == "takx_p4m")
        p4m_row["per_track"][0]["bytes"] = comp_row["per_track"][0]["bytes"] + 1
        v = check_p4m_no_loss(bad)
        expect(f"p4m_fail_plus1_{ck}", any(ck in msg and "t01" in msg for msg in v), str(v))

    no_p4m = copy.deepcopy(base)
    no_p4m["rows"] = [r for r in no_p4m["rows"] if r["key"] != "takx_p4m"]
    v = check_p4m_no_loss(no_p4m)
    expect("p4m_fail_missing_p4m", len(v) == 1 and "takx_p4m" in v[0], str(v))

    no_comp = copy.deepcopy(base)
    no_comp["rows"] = [r for r in no_comp["rows"] if r["key"] != "mac_c5000"]
    v = check_p4m_no_loss(no_comp)
    expect("p4m_fail_missing_comp", any("mac_c5000" in msg for msg in v), str(v))

    no_tracks = copy.deepcopy(base)
    no_tracks["tracks"] = []
    v = check_p4m_no_loss(no_tracks)
    expect("p4m_fail_empty_tracks", len(v) == 1 and "tracks" in v[0], str(v))

    sub_pass = copy.deepcopy(base)
    sub_pass["rows"] = [r for r in sub_pass["rows"] if r["key"] == "takx_p4m"]
    v = check_p4m_no_loss(sub_pass, baseline_doc=base)
    expect("p4m_subset_baseline_pass", not v, str(v))

    sub_fail = copy.deepcopy(sub_pass)
    sub_fail["rows"][0]["per_track"][0]["bytes"] = 801
    v = check_p4m_no_loss(sub_fail, baseline_doc=base)
    expect("p4m_subset_baseline_fail", any("mac_c5000" in msg for msg in v), str(v))

    committed_v2 = ROOT / "docs" / "assets" / "benchmark_public_v2.json"
    if committed_v2.is_file():
        v2_doc = json.loads(committed_v2.read_text(encoding="utf-8"))
        v = check_p4m_no_loss(v2_doc)
        expect("p4m_pass_committed_v2", not v, str(v))
        v = check_preset_monotonicity(v2_doc)
        expect("monotonic_pass_committed_v2", not v, str(v))

    # Shard round-trip and negative validation tests against committed v1 & v2 benchmark JSONs.
    def _split_into_shards(doc: dict, count: int) -> list[dict]:
        used_tools = sorted(doc.get("comparison_tools", {}).keys())
        tracks = doc["tracks"]
        shards_out: list[dict] = []
        for s_idx in range(count):
            s_tracks = [t for i, t in enumerate(tracks) if i % count == s_idx]
            s_ids = {t["id"] for t in s_tracks}
            s_rows = [
                {
                    "codec": r["codec"],
                    "key": r["key"],
                    "cli": r["cli"],
                    "per_track": [pt for pt in r["per_track"] if pt["id"] in s_ids],
                }
                for r in doc["rows"]
            ]
            shards_out.append(
                {
                    "schema_version": doc["schema_version"],
                    "corpus_name": doc["corpus_name"],
                    "corpus_manifest_sha256": doc["corpus_manifest_sha256"],
                    "shard": {"index": s_idx, "count": count},
                    "used_tools": used_tools,
                    "tracks": s_tracks,
                    "rows": s_rows,
                }
            )
        return shards_out

    def _expect_merge_error(label: str, man: dict, msha: str, shard_docs: list[dict], td: Path) -> None:
        paths: list[Path] = []
        for idx, sdoc in enumerate(shard_docs):
            sp = td / f"{label}_{idx}.json"
            sp.write_text(json.dumps(sdoc, indent=2) + "\n", encoding="utf-8", newline="\n")
            paths.append(sp)
        try:
            merge_shards(man, msha, paths)
            expect(label, False, "expected ValueError but merge succeeded")
        except ValueError:
            expect(label, True, "")

    with tempfile.TemporaryDirectory(prefix="takx_shard_selftest_") as td_s:
        td = Path(td_s)
        for tag, man_rel, bench_rel in (
            ("v1", "tools/public_corpus.json", "docs/assets/benchmark_public.json"),
            ("v2", "tools/public_corpus_v2.json", "docs/assets/benchmark_public_v2.json"),
        ):
            mp = ROOT / man_rel
            bp = ROOT / bench_rel
            if mp.is_file() and bp.is_file():
                man, msha = load_manifest(mp)
                raw_expected = bp.read_text(encoding="utf-8").replace("\r\n", "\n")
                doc_expected = json.loads(raw_expected)
                sdocs = _split_into_shards(doc_expected, 2)
                sp0 = td / f"{tag}_s0.json"
                sp1 = td / f"{tag}_s1.json"
                sp0.write_text(json.dumps(sdocs[0], indent=2) + "\n", encoding="utf-8", newline="\n")
                sp1.write_text(json.dumps(sdocs[1], indent=2) + "\n", encoding="utf-8", newline="\n")
                merged = merge_shards(man, msha, [sp0, sp1])
                raw_merged = json.dumps(merged, indent=2) + "\n"
                expect(
                    f"shard_merge_byte_exact_{tag}",
                    raw_merged == raw_expected,
                    f"len {len(raw_merged)} vs {len(raw_expected)}",
                )
                if tag == "v2":
                    # Missing shard (only shard 0 passed)
                    _expect_merge_error("shard_merge_missing_shard", man, msha, [sdocs[0]], td)
                    # Duplicate shard index
                    dup = copy.deepcopy(sdocs[1])
                    dup["shard"]["index"] = 0
                    _expect_merge_error("shard_merge_duplicate_index", man, msha, [sdocs[0], dup], td)
                    # Duplicate track across shards
                    dup_tr = copy.deepcopy(sdocs[1])
                    dup_tr["rows"][0]["per_track"].append(sdocs[0]["rows"][0]["per_track"][0])
                    _expect_merge_error("shard_merge_duplicate_track", man, msha, [sdocs[0], dup_tr], td)
                    # Missing track
                    miss_tr = copy.deepcopy(sdocs[1])
                    miss_tr["rows"][0]["per_track"].pop()
                    _expect_merge_error("shard_merge_missing_track", man, msha, [sdocs[0], miss_tr], td)
                    # Mismatched manifest SHA
                    bad_sha = copy.deepcopy(sdocs[1])
                    bad_sha["corpus_manifest_sha256"] = "0" * 64
                    _expect_merge_error("shard_merge_manifest_sha_mismatch", man, msha, [sdocs[0], bad_sha], td)
                    # Mismatched codec keys
                    bad_keys = copy.deepcopy(sdocs[1])
                    bad_keys["rows"].pop()
                    _expect_merge_error("shard_merge_codec_key_mismatch", man, msha, [sdocs[0], bad_keys], td)

    failed = [c for c in checks if not c[1]]
    if failed:
        for name, _, detail in failed:
            print(f"FAIL [bench_public self-test]: {name}: {detail}", file=sys.stderr)
        return 1
    print(f"PASS [bench_public self-test]: {len(checks)}/{len(checks)} checks passed")
    return 0


def compare_benchmark_json(fresh_path: Path, committed_path: Path, subset: bool = False) -> int:
    fresh_bytes = fresh_path.read_bytes()
    committed_bytes = committed_path.read_bytes()
    fresh_doc = json.loads(fresh_bytes.decode("utf-8"))
    if not subset and fresh_bytes == committed_bytes:
        violations = check_preset_monotonicity(fresh_doc)
        if violations:
            print(f"FAIL [bench_public]: {len(violations)} preset monotonicity violation(s) in {fresh_path}:", file=sys.stderr)
            for v in violations:
                print(f"  - {v}", file=sys.stderr)
            return 1
        sha = hashlib.sha256(fresh_bytes).hexdigest()
        print(f"PASS [bench_public]: {fresh_path} matches {committed_path} byte-for-byte (sha256={sha})")
        return 0

    committed_doc = json.loads(committed_bytes.decode("utf-8"))
    fresh_rows = {r["key"]: r for r in fresh_doc.get("rows", []) if "key" in r}
    committed_rows = {r["key"]: r for r in committed_doc.get("rows", []) if "key" in r}

    if subset:
        keys = sorted(fresh_rows.keys())
        print(f"SUBSET DIFF [bench_public]: {fresh_path} vs {committed_path} ({len(keys)} codec key(s))")
    else:
        keys = sorted(set(fresh_rows.keys()) | set(committed_rows.keys()))
        print(f"FAIL [bench_public]: {fresh_path} differs from {committed_path}", file=sys.stderr)

    out_stream = sys.stdout if subset else sys.stderr
    for key in keys:
        old_r = committed_rows.get(key)
        new_r = fresh_rows.get(key)
        if old_r is None:
            nb = new_r.get("bytes")
            ns = f"{int(nb):,} B" if nb is not None else f"Unsupported ({new_r.get('supported_tracks', 0)}/{new_r.get('total_tracks', 0)})"
            print(f"  + {key}: new={ns}", file=out_stream)
            continue
        if new_r is None:
            ob = old_r.get("bytes")
            os_ = f"{int(ob):,} B" if ob is not None else f"Unsupported ({old_r.get('supported_tracks', 0)}/{old_r.get('total_tracks', 0)})"
            print(f"  - {key}: missing (was {os_})", file=out_stream)
            continue
        old_b = old_r.get("bytes")
        new_b = new_r.get("bytes")
        if old_b is not None and new_b is not None:
            old_bi, new_bi = int(old_b), int(new_b)
            delta_b = new_bi - old_bi
            line = f"  ~ {key}: {old_bi:,} -> {new_bi:,} B ({delta_b:+,} B)"
        else:
            old_int = old_r.get("int_bytes")
            new_int = new_r.get("int_bytes")
            old_sup = f"{old_r.get('supported_tracks', '?')}/{old_r.get('total_tracks', '?')}"
            new_sup = f"{new_r.get('supported_tracks', '?')}/{new_r.get('total_tracks', '?')}"
            line = f"  ~ {key}: supported {old_sup} -> {new_sup}, int_bytes {old_int} -> {new_int}"
        old_w = (old_r.get("work") or {}).get("macs")
        new_w = (new_r.get("work") or {}).get("macs")
        if old_w is not None and new_w is not None:
            old_wi, new_wi = int(old_w), int(new_w)
            delta_w = new_wi - old_wi
            ratio_w = (old_wi / new_wi) if new_wi > 0 else 0.0
            line += f" | MACs: {old_wi:,} -> {new_wi:,} ({delta_w:+,}, {ratio_w:.3f}x)"
        elif (old_b != new_b) or (old_r != new_r):
            line += " (metadata/track diff)"
        else:
            line += " (unchanged)"
        print(line, file=out_stream)

    if subset:
        return 0

    diff_lines = list(difflib.unified_diff(
        committed_bytes.decode("utf-8", errors="replace").splitlines(),
        fresh_bytes.decode("utf-8", errors="replace").splitlines(),
        fromfile=str(committed_path),
        tofile=str(fresh_path),
        lineterm="",
    ))
    for dl in diff_lines[:80]:
        print(dl, file=sys.stderr)
    if len(diff_lines) > 80:
        print(f"... ({len(diff_lines) - 80} more diff lines truncated)", file=sys.stderr)

    update_flag = "--update-readme-v2" if int(committed_doc.get("schema_version", 1)) == 2 else "--update-readme"
    print(
        f"\nAction: commit the updated {committed_path}, update README.md via "
        f"`python3 tools/bench_public.py {update_flag} {committed_path} README.md`, "
        "and include a before-and-after byte/work summary line in the PR description.",
        file=sys.stderr,
    )
    return 1


def main() -> int:
    ap = argparse.ArgumentParser(description="Run deterministic public-corpus lossless audio benchmark.")
    ap.add_argument("--manifest", default=str(DEFAULT_MANIFEST), help="Path to public_corpus.json")
    ap.add_argument("--validate-manifest", action="store_true", help="Validate manifest schema and hashes, then exit")
    ap.add_argument("--cache-dir", default=str(ROOT / "build" / "public_corpus_cache"), help="Cache dir for downloaded FLACs")
    ap.add_argument("--codecs", default="all", help="Codec subset: all, takx, or comma-separated keys")
    ap.add_argument("--takc", help="Path to takc binary")
    ap.add_argument("--ref-takc", help="Path to Reference Takc.exe")
    ap.add_argument("--flac", help="Path to reference flac CLI")
    ap.add_argument("--wavpack", help="Path to reference wavpack CLI")
    ap.add_argument("--wvunpack", help="Path to reference wvunpack CLI")
    ap.add_argument("--mac", help="Path to Monkey's Audio mac CLI")
    ap.add_argument("--ofr", help="Path to OptimFROG ofr CLI")
    ap.add_argument("--halac", help="Path to HALAC CLI executable")
    ap.add_argument("--json", help="Write deterministic benchmark JSON to path")
    ap.add_argument("--render-table", help="Render Markdown table from existing benchmark JSON")
    ap.add_argument("--update-readme", nargs=2, metavar=("JSON_PATH", "README_PATH"), help="Update README v1 table between markers")
    ap.add_argument("--update-readme-v2", nargs=2, metavar=("JSON_PATH", "README_PATH"), help="Update README v2 table between markers")
    ap.add_argument("--compare", nargs=2, metavar=("FRESH_JSON", "COMMITTED_JSON"), help="Fail (exit 1) if fresh JSON differs byte-for-byte from committed JSON")
    ap.add_argument("--diff-subset", nargs=2, metavar=("FRESH_JSON", "COMMITTED_JSON"), help="Print before-and-after delta for a codec subset run without failing")
    ap.add_argument("--check-monotonic", metavar="JSON_PATH", help="Verify per-track TAK-X preset ladder monotonicity (p0 >= p1 >= p2 >= p3 >= p4 >= p4m)")
    ap.add_argument("--check-p4m-no-loss", metavar="JSON_PATH", help="Verify takx_p4m is no larger than Monkey's Audio and TAK-compat on every track")
    ap.add_argument("--baseline", metavar="JSON_PATH", help="Optional committed benchmark JSON supplying competitor rows for --check-p4m-no-loss subset runs")
    ap.add_argument("--self-test", action="store_true", help="Run self-tests for benchmark gates and exit")
    ap.add_argument("--shard-index", type=int, default=0, help="Zero-based track shard index (default 0)")
    ap.add_argument("--shard-count", type=int, default=1, help="Total number of track shards (default 1)")
    ap.add_argument("--merge-shards", nargs="+", metavar="SHARD_JSON", help="Merge sharded benchmark JSON files into canonical JSON")
    args = ap.parse_args()

    if args.self_test:
        return run_self_tests()

    if args.check_p4m_no_loss:
        doc = json.loads(Path(args.check_p4m_no_loss).read_text(encoding="utf-8"))
        baseline_doc = json.loads(Path(args.baseline).read_text(encoding="utf-8")) if args.baseline else None
        violations = check_p4m_no_loss(doc, baseline_doc=baseline_doc)
        if violations:
            print(f"FAIL [bench_public]: {len(violations)} takx_p4m no-loss violation(s) in {args.check_p4m_no_loss}:", file=sys.stderr)
            for v in violations:
                print(f"  - {v}", file=sys.stderr)
            return 1
        print(
            f"PASS [bench_public]: takx_p4m is no larger than {', '.join(P4M_NO_LOSS_COMPETITORS)} "
            f"across {len(doc.get('tracks', []))} tracks"
        )
        return 0

    if args.check_monotonic:
        doc = json.loads(Path(args.check_monotonic).read_text(encoding="utf-8"))
        present = [k for k in TAKX_LADDER if any(r.get("key") == k for r in doc.get("rows", []))]
        violations = check_preset_monotonicity(doc)
        if violations:
            print(f"FAIL [bench_public]: {len(violations)} preset monotonicity violation(s) in {args.check_monotonic}:", file=sys.stderr)
            for v in violations:
                print(f"  - {v}", file=sys.stderr)
            return 1
        print(
            f"PASS [bench_public]: TAK-X preset ladder monotonic across "
            f"{len(doc.get('tracks', []))} tracks and {len(present)} presets"
        )
        return 0

    if args.compare:
        return compare_benchmark_json(Path(args.compare[0]), Path(args.compare[1]), subset=False)

    if args.diff_subset:
        return compare_benchmark_json(Path(args.diff_subset[0]), Path(args.diff_subset[1]), subset=True)

    if args.render_table:
        doc = json.loads(Path(args.render_table).read_text(encoding="utf-8"))
        sys.stdout.write(render_table_markdown(doc))
        return 0

    if args.update_readme:
        json_p, readme_p = Path(args.update_readme[0]), Path(args.update_readme[1])
        doc = json.loads(json_p.read_text(encoding="utf-8"))
        changed = update_readme_section(readme_p, render_table_markdown(doc))
        print(f"README updated: {changed}")
        return 0

    if args.update_readme_v2:
        json_p, readme_p = Path(args.update_readme_v2[0]), Path(args.update_readme_v2[1])
        doc = json.loads(json_p.read_text(encoding="utf-8"))
        changed = update_readme_section(
            readme_p,
            render_v2_table_markdown(doc),
            "<!-- PUBLIC_BENCH_V2_TABLE_START -->",
            "<!-- PUBLIC_BENCH_V2_TABLE_END -->",
        )
        print(f"README v2 updated: {changed}")
        return 0

    manifest_path = Path(args.manifest).resolve()
    manifest, manifest_sha = load_manifest(manifest_path)
    validate_manifest(manifest)

    if args.merge_shards:
        doc = merge_shards(manifest, manifest_sha, [Path(p) for p in args.merge_shards])
        if args.json:
            out_p = Path(args.json)
            out_p.parent.mkdir(parents=True, exist_ok=True)
            out_p.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8", newline="\n")
        else:
            sys.stdout.write(render_table_markdown(doc))
        return 0

    if args.validate_manifest:
        print(
            f"PASS [public_corpus]: {len(manifest['tracks'])} tracks, "
            f"{manifest['total_duration_s']:.1f} s, {manifest['total_pcm_bytes']:,} B PCM, "
            f"{len(manifest['comparison_tools'])} tools pinned (sha256={manifest_sha[:16]})"
        )
        return 0

    doc = run_benchmark(manifest, manifest_sha, args)
    if args.shard_count == 1:
        table_md = render_table_markdown(doc)
        sys.stdout.write(table_md)

    if args.json:
        out_p = Path(args.json)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8", newline="\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
