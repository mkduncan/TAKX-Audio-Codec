"""Do the tracks use every sample value? If not: the size when the values are numbered without the gaps (exact, with the side
information), for the whole track, for each channel and for blocks. Usage: codes.py <takc> <flac>"""
import lzma, subprocess, sys, time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import numpy as np
sys.path.insert(0, "tools")
from bench_public import load_manifest, prepare_excerpts, canonical_wav_bytes, extract_wav_pcm
takc, flac = sys.argv[1:3]
work = Path("work").resolve(); work.mkdir(exist_ok=True)
man, _ = load_manifest(Path("tools/public_corpus_v2.json"))
T = prepare_excerpts(man, Path("bench_corpus_cache"), work, flac)

def load(t):
    b, ch = t["bits_per_sample"], t["channels"]
    raw = np.frombuffer(t["pcm"], np.uint8).reshape(-1, b // 8)
    if b == 8: x = raw[:, 0].astype(np.int64) - 128
    elif b == 16: x = np.frombuffer(t["pcm"], "<i2").astype(np.int64)
    else: x = raw[:, 0].astype(np.int64) | raw[:, 1].astype(np.int64) << 8 | raw[:, 2].astype(np.int8).astype(np.int64) << 16
    return x.reshape(-1, ch)

def pcm(x, b):
    if b == 8: return (x + 128).astype(np.uint8).tobytes()
    if b == 16: return x.astype("<i2").tobytes()
    return x.astype("<i4").view(np.uint8).reshape(-1, 4)[:, :3].tobytes()

def lattice(u):
    """step g with u = round(k g) (or floor, or towards zero) for every used value: interval of g, or None"""
    u = u[u > 0]
    if len(u) < 16: return None
    for name, lo, hi in (("round", -.5, .5), ("floor", 0., 1.)):
        # grow from the smallest values: k is known while the error of g times k stays below half a step
        d = np.diff(u[:64]); g = float(np.median(d)); g = max(g, 1.0)
        for start in (u[0] / max(1, round(u[0] / g)), g, float(np.mean(d))):
            a, b, g0, ok = 0.0, 1e18, start, True
            for v in u:
                k = max(1, round(v / g0)) if name == "round" else max(1, round((v + .5) / g0))
                na, nb = max(a, (v + lo) / k), min(b, (v + hi) / k)
                if na > nb + 1e-12: ok = False; break
                a, b = na, nb; g0 = (a + b) / 2
            if ok and g0 > 1.02: return name, a, b
    return None

def size(x, t, tag, presets=("p0", "p2", "p4m")):
    b = t["bits_per_sample"]; w = work / f"{t['id']}_{tag}.wav"; o = work / f"{t['id']}_{tag}.takx"; d = work / f"{t['id']}_{tag}.d.wav"
    raw = pcm(x, b); w.write_bytes(canonical_wav_bytes(raw, t["sample_rate"], x.shape[1], b, sample_format="pcm")); r = []
    for p in presets:
        subprocess.run([takc, "-e", "-x", "-" + p, "-tn1", "-overwrite", "-q", str(w), str(o)], check=True)
        subprocess.run([takc, "-d", "-tn1", "-overwrite", "-q", str(o), str(d)], check=True)
        assert extract_wav_pcm(d)[4] == raw; r.append(o.stat().st_size)
    subprocess.run([flac, "-8", "-f", "-s", "--no-padding", "-o", str(o), str(w)], check=True); r.append(o.stat().st_size)
    for f in (w, o, d): f.unlink(missing_ok=True)
    return r

def mapping(x):
    u = np.unique(x); z = np.searchsorted(u, 0); y = np.searchsorted(u, x) - z
    assert np.array_equal(u[y + z], x)
    bits = np.zeros(int(u[-1] - u[0]) + 1, np.uint8); bits[u - u[0]] = 1
    side = len(lzma.compress(np.packbits(bits).tobytes(), preset=6)) + 16
    return u, y, side

def one(t):
    if t["sample_format"] != "pcm": return None
    x = load(t); b = t["bits_per_sample"]; L = [f"{t['id']} {b} bit {t['sample_rate']} Hz {x.shape[1]} ch"]
    u, y, side = mapping(x)
    q = np.quantile(np.abs(x), .5); inner = u[(np.abs(u) <= max(q, 4))]; span = 2 * int(max(q, 4)) + 1
    hist = np.bincount((x[np.abs(x) <= max(q, 4)] + int(max(q, 4))).ravel(), minlength=span); exp = hist.mean()
    L.append(f"  values used {len(u)} of {int(u[-1]-u[0])+1} between {u[0]} and {u[-1]}; within the median magnitude {len(inner)} of {span} ({100*len(inner)/span:.1f}%), {exp:.1f} samples for each value there; smallest positive ones {u[u>0][:14].tolist()}")
    lat = [lattice(np.unique(x[:, c])) for c in range(x.shape[1])]; L.append(f"  one step for all values: {lat}")
    base = size(x, t, "a"); L.append(f"  as it is      p0 {base[0]} p2 {base[1]} p4m {base[2]} flac-8 {base[3]}")
    if len(inner) / span < 0.97 and exp > 3:
        v = size(y, t, "b"); L.append(f"  one table     p0 {v[0]} p2 {v[1]} p4m {v[2]} flac-8 {v[3]} + table {side}: p4m {100*((v[2]+side)/base[2]-1):+.2f}%, with a step instead of the table {100*(v[2]/base[2]-1):+.2f}%, p2 {100*(v[1]/base[1]-1):+.2f}%, p0 {100*(v[0]/base[0]-1):+.2f}%")
        if x.shape[1] == 2:
            m = [mapping(x[:, c:c+1]) for c in range(2)]; v = size(np.hstack([k[1] for k in m]), t, "c"); s = sum(k[2] for k in m)
            L.append(f"  table per ch  p0 {v[0]} p2 {v[1]} p4m {v[2]} + tables {s}: p4m {100*((v[2]+s)/base[2]-1):+.2f}%, without tables {100*(v[2]/base[2]-1):+.2f}%")
    return "\n".join(L), base, t
with ThreadPoolExecutor(4) as ex:
    for r in ex.map(one, T):
        if r: print(r[0], flush=True)
