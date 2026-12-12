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
)
ALLOWED_LICENSES = ("CC0-1.0", "Public Domain Mark 1.0")


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            blk = f.read(262144)
            if not blk:
                break
            h.update(blk)
    return h.hexdigest()


def canonical_wav_bytes(pcm: bytes, sr: int, ch: int, bps: int) -> bytes:
    ba = ch * (bps // 8)
    br = sr * ba
    dlen = len(pcm)
    pad = b"\x00" if (dlen & 1) else b""
    riff_sz = 4 + (8 + 16) + (8 + dlen + len(pad))
    hdr = struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF",
        riff_sz,
        b"WAVE",
        b"fmt ",
        16,
        1,
        ch,
        sr,
        br,
        ba,
        bps,
        b"data",
        dlen,
    )
    return hdr + pcm + pad


def extract_wav_pcm(path: Path) -> tuple[int, int, int, bytes]:
    raw = path.read_bytes()
    if len(raw) < 12 or raw[:4] not in (b"RIFF", b"RF64") or raw[8:12] != b"WAVE":
        raise ValueError(f"Invalid WAV container: {path}")
    pos = 12
    ds64_data_sz: int | None = None
    channels = 0
    sr = 0
    bps = 0
    pcm = b""
    found_data = False
    while pos + 8 <= len(raw):
        cid = raw[pos : pos + 4]
        csz = struct.unpack_from("<I", raw, pos + 4)[0]
        pos += 8
        if cid == b"ds64" and csz >= 16:
            ds64_data_sz = struct.unpack_from("<Q", raw, pos + 8)[0]
        elif cid == b"fmt " and csz >= 16:
            _ftag, channels, sr, _br, _ba, bps = struct.unpack_from("<HHIIHH", raw, pos)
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
    return sr, channels, bps, pcm


def load_manifest(path: Path) -> tuple[dict, str]:
    raw = path.read_bytes()
    return json.loads(raw.decode("utf-8")), hashlib.sha256(raw).hexdigest()


def validate_manifest(doc: dict) -> None:
    if doc.get("schema_version") != 1:
        raise ValueError("manifest schema_version must equal 1")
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
        dur_s = int(t["duration_s"])
        start_s = int(t["start_s"])
        start_fr = int(t["start_frame"])
        n_fr = int(t["n_frames"])
        pcm_b = int(t["pcm_bytes"])
        wav_b = int(t["excerpt_wav_bytes"])

        if bps not in (16, 24) or ch < 1 or sr <= 0:
            raise ValueError(f"{tid}: invalid format {sr}/{ch}/{bps}")
        if start_fr != start_s * sr:
            raise ValueError(f"{tid}: start_frame {start_fr} != start_s*sr ({start_s * sr})")
        if n_fr != dur_s * sr:
            raise ValueError(f"{tid}: n_frames {n_fr} != duration_s*sr ({dur_s * sr})")
        exp_pcm = n_fr * ch * (bps // 8)
        if pcm_b != exp_pcm:
            raise ValueError(f"{tid}: pcm_bytes {pcm_b} != {exp_pcm}")
        if wav_b != pcm_b + 44:
            raise ValueError(f"{tid}: excerpt_wav_bytes {wav_b} != {pcm_b + 44}")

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
        src_flac = src_dir / f"{tid}.flac"
        download_with_retry(t["source_url"], src_flac, t["source_sha256"])

        full_wav = work_dir / f"{tid}_full.wav"
        if flac_bin:
            run_checked([flac_bin, "-d", "-f", "-s", "-o", str(full_wav), str(src_flac)])
        else:
            pcm_codec = "pcm_s24le" if int(t["bits_per_sample"]) == 24 else "pcm_s16le"
            run_checked(["ffmpeg", "-nostdin", "-y", "-v", "error", "-threads", "1", "-i", str(src_flac), "-c:a", pcm_codec, str(full_wav)])

        sr, ch, bps, full_pcm = extract_wav_pcm(full_wav)
        full_wav.unlink(missing_ok=True)
        if (sr, ch, bps) != (int(t["sample_rate"]), int(t["channels"]), int(t["bits_per_sample"])):
            raise RuntimeError(
                f"{tid}: decoded format {(sr, ch, bps)} != expected "
                f"{(t['sample_rate'], t['channels'], t['bits_per_sample'])}"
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

        wav_bytes = canonical_wav_bytes(pcm_slice, sr, ch, bps)
        wav_sha = hashlib.sha256(wav_bytes).hexdigest()
        if wav_sha != t["excerpt_wav_sha256"]:
            raise RuntimeError(
                f"{tid}: excerpt WAV SHA-256 {wav_sha} != pinned {t['excerpt_wav_sha256']}"
            )
        wav_path = wav_dir / f"{tid}.wav"
        wav_path.write_bytes(wav_bytes)
        prepared.append({**t, "wav_path": wav_path, "pcm": pcm_slice})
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


def _run_track(spec: dict, cdir: Path, t: dict) -> tuple[int, dict, dict | None]:
    enc_path = cdir / f"{t['id']}{spec['ext']}"
    dec_path = cdir / f"{t['id']}_dec.wav"
    cmd_e, env_e = spec["enc"](t["wav_path"], enc_path)
    enc_out = run_checked(cmd_e, env_e)
    cmd_d, env_d = spec["dec"](enc_path, dec_path)
    run_checked(cmd_d, env_d)

    dsr, dch, dbps, dpcm = extract_wav_pcm(dec_path)
    if (dsr, dch, dbps) != (int(t["sample_rate"]), int(t["channels"]), int(t["bits_per_sample"])):
        raise RuntimeError(f"Format mismatch on decode for {spec['key']} / {t['id']}")
    if dpcm != t["pcm"]:
        raise RuntimeError(f"BIT-EXACT VERIFICATION FAILED for {spec['key']} / {t['id']}")

    sz = enc_path.stat().st_size
    track_entry: dict = {"id": t["id"], "bytes": sz}
    tw: dict[str, int] | None = None
    m = WORK_RE.search(enc_out) if spec["key"].startswith("takx_") else None
    if m:
        tw = {k: int(v) for k, v in zip(WORK_KEYS, m.groups())}
        track_entry["work"] = tw
    enc_path.unlink(missing_ok=True)
    dec_path.unlink(missing_ok=True)
    return sz, track_entry, tw


def run_benchmark(manifest: dict, manifest_sha: str, args: argparse.Namespace) -> dict:
    specs = filter_specs(build_specs(args), args.codecs)
    if not specs:
        raise RuntimeError("No codecs selected or configured; pass --takc and/or comparison tool binaries.")

    cache_dir = Path(args.cache_dir).resolve()
    with tempfile.TemporaryDirectory(prefix="takx_pub_bench_") as td_s:
        work_dir = Path(td_s)
        tracks = prepare_excerpts(manifest, cache_dir, work_dir, args.flac)
        total_pcm = sum(int(t["pcm_bytes"]) for t in tracks)
        total_dur = sum(float(t["duration_s"]) for t in tracks)

        rows: list[dict] = []
        used_tools: set[str] = set()
        for spec in specs:
            cdir = work_dir / spec["key"]
            cdir.mkdir(parents=True, exist_ok=True)
            total_bytes = 0
            per_track: list[dict] = []
            row_work: dict[str, int] = {k: 0 for k in WORK_KEYS}
            all_have_work = spec["key"].startswith("takx_")

            if tracks and spec["tool_id"] in {"flac", "wavpack", "mac", "ofr"}:
                with ThreadPoolExecutor(max_workers=min(len(tracks), os.cpu_count() or 1)) as ex:
                    results = list(ex.map(lambda tr: _run_track(spec, cdir, tr), tracks))
            else:
                results = [_run_track(spec, cdir, tr) for tr in tracks]

            for sz, track_entry, tw in results:
                total_bytes += sz
                if tw is not None:
                    for k, v in tw.items():
                        row_work[k] += v
                else:
                    all_have_work = False
                per_track.append(track_entry)

            print(
                f"[bench] {spec['key']}: {total_bytes} B ({100.0 * total_bytes / total_pcm:.2f}%)",
                file=sys.stderr,
                flush=True,
            )

            if spec["tool_id"]:
                used_tools.add(spec["tool_id"])
            row_entry: dict = {
                "codec": spec["codec"],
                "key": spec["key"],
                "cli": spec["cli"],
                "bytes": total_bytes,
                "ratio_pct": round(100.0 * total_bytes / total_pcm, 6),
                "per_track": per_track,
            }
            if all_have_work and tracks:
                row_entry["work"] = row_work
            rows.append(row_entry)

    rows.sort(key=lambda r: (r["bytes"], r["key"]))
    ref_bytes = next((r["bytes"] for r in rows if r["key"] == "ref_p4m"), None)
    flac_bytes = next((r["bytes"] for r in rows if r["key"] == "flac_8"), None)
    ref_pct = (100.0 * ref_bytes / total_pcm) if ref_bytes is not None else None
    flac_pct = (100.0 * flac_bytes / total_pcm) if flac_bytes is not None else None

    for r in rows:
        pct = 100.0 * r["bytes"] / total_pcm
        r["vs_ref_pp"] = round(pct - ref_pct, 6) if ref_pct is not None else None
        r["vs_flac_pp"] = round(pct - flac_pct, 6) if flac_pct is not None else None

    comp_tools = {
        k: manifest["comparison_tools"][k]
        for k in sorted(used_tools)
        if k in manifest.get("comparison_tools", {})
    }
    manifest_tracks = [
        {k: v for k, v in t.items()}
        for t in manifest["tracks"]
    ]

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


def render_table_markdown(doc: dict) -> str:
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


def update_readme_section(readme_path: Path, table_md: str) -> bool:
    start_marker = "<!-- PUBLIC_BENCH_TABLE_START -->"
    end_marker = "<!-- PUBLIC_BENCH_TABLE_END -->"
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


def compare_benchmark_json(fresh_path: Path, committed_path: Path, subset: bool = False) -> int:
    fresh_bytes = fresh_path.read_bytes()
    committed_bytes = committed_path.read_bytes()
    if not subset and fresh_bytes == committed_bytes:
        sha = hashlib.sha256(fresh_bytes).hexdigest()
        print(f"PASS [bench_public]: {fresh_path} matches {committed_path} byte-for-byte (sha256={sha})")
        return 0

    fresh_doc = json.loads(fresh_bytes.decode("utf-8"))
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
            print(f"  + {key}: new={int(new_r['bytes']):,} B", file=out_stream)
            continue
        if new_r is None:
            print(f"  - {key}: missing (was {int(old_r['bytes']):,} B)", file=out_stream)
            continue
        old_b = int(old_r["bytes"])
        new_b = int(new_r["bytes"])
        delta_b = new_b - old_b
        line = f"  ~ {key}: {old_b:,} -> {new_b:,} B ({delta_b:+,} B)"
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

    print(
        "\nAction: commit the updated docs/assets/benchmark_public.json, update README.md via "
        "`python3 tools/bench_public.py --update-readme docs/assets/benchmark_public.json README.md`, "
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
    ap.add_argument("--update-readme", nargs=2, metavar=("JSON_PATH", "README_PATH"), help="Update README table between markers")
    ap.add_argument("--compare", nargs=2, metavar=("FRESH_JSON", "COMMITTED_JSON"), help="Fail (exit 1) if fresh JSON differs byte-for-byte from committed JSON")
    ap.add_argument("--diff-subset", nargs=2, metavar=("FRESH_JSON", "COMMITTED_JSON"), help="Print before-and-after delta for a codec subset run without failing")
    args = ap.parse_args()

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

    manifest_path = Path(args.manifest).resolve()
    manifest, manifest_sha = load_manifest(manifest_path)
    validate_manifest(manifest)

    if args.validate_manifest:
        print(
            f"PASS [public_corpus]: {len(manifest['tracks'])} tracks, "
            f"{manifest['total_duration_s']:.1f} s, {manifest['total_pcm_bytes']:,} B PCM, "
            f"{len(manifest['comparison_tools'])} tools pinned (sha256={manifest_sha[:16]})"
        )
        return 0

    doc = run_benchmark(manifest, manifest_sha, args)
    table_md = render_table_markdown(doc)
    sys.stdout.write(table_md)

    if args.json:
        out_p = Path(args.json)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8", newline="\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
