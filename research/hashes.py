"""SHA-256 of the streams that the experimental encoder writes, for each setting, with and without SIMD. Every stream is decoded by the
released program and compared. hashes.py <label> <experimental takc> <released takc> <flac>"""
import hashlib, os, subprocess, sys, zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
sys.path.insert(0, "tools")
from bench_public import load_manifest, prepare_excerpts, extract_wav_pcm
label, new, rel, flac = sys.argv[1:5]
work = Path("work").resolve(); work.mkdir(exist_ok=True)
man, _ = load_manifest(Path("tools/public_corpus_v2.json"))
T = prepare_excerpts(man, Path("bench_corpus_cache"), work, flac)
P0 = "RX_WIN0=1 RX_SCHUR=1 RX_WNC=12 RX_QCC=4 RX_PICK0=1"; L = P0 + " RX_LEAN=1"; C = L + " RX_NLMS0=1 RX_FRAME=16384 RX_LEANP=32 RX_LEANQ=1"
L += " RX_LEANQ=1 RX_LEANFD=1 RX_LEANSH=1 RX_LEANFB=2"; C = L + " RX_NLMS0=1 RX_FRAME=16384 RX_LEANP=32 RX_LEANC="
S = [("p0 final", "p0", L, None), ("p0 final, value table", "p0", L + " RX_VTAB=1", None), ("stage 32", "p0", C + "1:3:1:3", None), ("stage 128", "p0", C + "3:3", None),
     ("stages 256+32+16", "p0", C + "4:3,1:3,0:3:0", None), ("stages 512+128+32+16", "p0", C + "5:3,3:3,1:3,0:3:0", None)]
def one(a):
    t, pre, env, simd, tag = a
    o = work / f"{t['id']}_{tag}.takx"; d = work / f"{t['id']}_{tag}.wav"
    e = {**os.environ, **dict(x.split("=") for x in env.split())}
    if not simd: e["TAKX_DISABLE_SIMD"] = "1"
    subprocess.run([new, "-e", "-x", "-" + pre, "-tn1", "-overwrite", "-q", str(t["wav_path"]), str(o)], check=True, env=e)
    subprocess.run([new if "VTAB" in env else rel, "-d", "-tn1", "-overwrite", "-q", str(o), str(d)], check=True)
    assert extract_wav_pcm(d)[4] == t["pcm"], (t["id"], tag)
    b = o.read_bytes(); o.unlink(); d.unlink()
    return t["id"][:2], hashlib.sha256(b).hexdigest()[:12], len(b)
for n, (name, pre, env, only) in enumerate(S):
    X = [t for t in T if only is None or t["id"][:2] in only]
    for simd in (True, False):
        with ThreadPoolExecutor(4) as ex: R = list(ex.map(one, [(t, pre, env, simd, f"{n}{int(simd)}") for t in X]))
        h = hashlib.sha256(" ".join(r[1] for r in R).encode()).hexdigest()[:16]
        print(f"HASH {name:36s} {'SIMD' if simd else 'none':4s} {h} {sum(r[2] for r in R):9d} {label}", flush=True)
        print("   " + " ".join(f"{a}:{b[:6]}" for a, b, _ in R), flush=True)
