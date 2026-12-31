"""Backward-adaptive least squares against -p4m: bytes per track. top.py <takc> <oracle> <config file> [track,track]"""
import os, re, subprocess, sys, time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
sys.path.insert(0, "tools")
from bench_public import load_manifest, prepare_excerpts
takc, oracle, spec = sys.argv[1:4]
work = Path("work").resolve(); work.mkdir(exist_ok=True)
man, _ = load_manifest(Path("tools/public_corpus_v2.json"))
T = [t for t in prepare_excerpts(man, Path("bench_corpus_cache"), work, None) if t["channels"] <= 2 and t["sample_format"] == "pcm"]
if len(sys.argv) > 4: T = [t for t in T if t["id"][:2] in sys.argv[4].split(",")]
cfg = [l.strip() for l in Path(spec).read_text().splitlines() if l.strip() and not l.startswith("#")]
def prep(t):
    f = work / (t["id"] + ".takx")
    subprocess.run([takc, "-e", "-x", "-p4m", "-tn1", "-overwrite", "-q", str(t["wav_path"]), str(f)], check=True)
    d = work / (t["id"] + ".dump")
    subprocess.run([takc, "-d", "-tn1", "-overwrite", "-q", str(f), str(work / (t["id"] + ".d.wav"))], check=True, env={**os.environ, "RX_DUMP": str(d)})
    return f.stat().st_size, d
def go(a):
    t, c, d = a
    t0 = time.time(); r = subprocess.run([oracle, str(t["wav_path"]), str(d) if "post=1" in c or c == cfg[0] else "-", c], stdout=subprocess.PIPE, check=True, text=True).stdout
    return {m[0]: (int(m[1]), float(m[2])) for m in re.findall(r"^(\S+) rans (\d+) adaptive (\S+)", r, re.M)}, time.time() - t0
with ThreadPoolExecutor(4) as ex:
    P = dict(zip([t["id"] for t in T], ex.map(prep, T)))
    J = [(t, c, P[t["id"]][1]) for c in cfg for t in T]
    fut = [ex.submit(go, j) for j in J]
    tot4 = sum(P[t["id"]][0] for t in T)
    print(f"{len(T)} tracks, -p4m {tot4} bytes = 100%", flush=True)
    done = {}; k = 0
    for c in cfg:
        rs = {}; sec = 0
        for t in T:
            r, s = fut[k].result(); k += 1; sec += s
            for n, v in r.items():
                if n == "p4m_residual" and n in done: continue
                rs.setdefault(n, {})[t["id"]] = v
        for n, v in rs.items():
            done[n] = v; b = sum(x[0] for x in v.values()); a = sum(x[1] for x in v.values())
            pt = " ".join(f"{i[:2]}:{100*(x[0]/P[i][0]-1):+.2f}" for i, x in v.items())
            print(f"{c if n != 'p4m_residual' else n:70s} {b:10d} {100*(b/tot4-1):+.3f}%  adaptive coder {100*(a/tot4-1) if a else 0:+.3f}%  {sec:.0f}s | {pt}", flush=True)
