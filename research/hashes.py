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
P2 = "RX_NOFD=2 RX_NODIFF=1 RX_NOFINE=1 RX_NODSH=1 RX_NOPOL=1 RX_NOCOV=1 RX_NOIRLS=1 RX_TAPS=4 RX_KEEP=2 RX_WIN2=1 RX_PROBE=16"
S = [("p0 unchanged settings", "p0", "", None), ("p0 fit only", "p0", P0, None), ("p0 short path", "p0", L, None), ("p0 short path, stereo by residual", "p0", L + " RX_LEANQ=1", None),
     ("stages 32", "p0", C + " RX_LEANC=1:3:1:3", None), ("stages 256+32+16", "p0", C + " RX_LEANC=4:3,1:3,0:3:0", None), ("stages x32+512+128+32+16", "p0", C + " RX_LEANC=6:3,5:3,3:3,1:3", None),
     ("p2 short search, guard", "p2", P2, ("03", "07", "12", "15"))]
def one(a):
    t, pre, env, simd, tag = a
    o = work / f"{t['id']}_{tag}.takx"; d = work / f"{t['id']}_{tag}.wav"
    e = {**os.environ, **dict(x.split("=") for x in env.split())}
    if not simd: e["TAKX_DISABLE_SIMD"] = "1"
    subprocess.run([new, "-e", "-x", "-" + pre, "-tn1", "-overwrite", "-q", str(t["wav_path"]), str(o)], check=True, env=e)
    subprocess.run([rel, "-d", "-tn1", "-overwrite", "-q", str(o), str(d)], check=True)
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
if label.startswith("ubuntu x64 GCC"):
    # What do released decoders do with a stream that needs something they do not know?
    w = str(T[2]["wav_path"]); o = work / "r.takx"; subprocess.run([rel, "-e", "-x", "-p0", "-overwrite", "-q", w, str(o)], check=True); b = o.read_bytes()
    def crc(x): return zlib.crc32(x).to_bytes(4, "little")
    h = bytearray(b[:34]); assert crc(bytes(h[:30])) == bytes(h[30:34]); h[5] |= 0x40; h[30:34] = crc(bytes(h[:30]))
    (work / "flag.takx").write_bytes(bytes(h) + b[34:])
    pay = b"table"; ch = bytes([4]) + len(pay).to_bytes(8, "little"); (work / "chunk.takx").write_bytes(b[:34] + ch + pay + crc(pay) + b[34:])
    for f in ("flag", "chunk"):
        d = work / (f + ".wav"); d.unlink(missing_ok=True)
        for args in (["-d", "-overwrite", "-q", str(work / (f + ".takx")), str(d)], ["-t", str(work / (f + ".takx"))]):
            r = subprocess.run([rel, *args], capture_output=True, text=True)
            print(f"REFUSE {f} {args[0]}: exit {r.returncode}, output file left: {d.exists()}, says: {(r.stderr + r.stdout).strip()[:300]!r}", flush=True)
