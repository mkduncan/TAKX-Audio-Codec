"""Which part of Sac's predictor gives its gain? Bytes of its own coder, and its residual in TAKX's coder, against -p4m.
sacpart.py <takc> <oracle> <sac> <config file: 'name | ENV=1 ENV=2'> <track,track>"""
import os, re, subprocess, sys, time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
sys.path.insert(0, "tools")
from bench_public import load_manifest, prepare_excerpts
takc, oracle, sac, spec, only = sys.argv[1:6]
work = Path("work").resolve(); work.mkdir(exist_ok=True)
man, _ = load_manifest(Path("tools/public_corpus_v2.json"))
T = [t for t in prepare_excerpts(man, Path("bench_corpus_cache"), work, None) if t["id"][:2] in only.split(",")]
def base(t):
    f = work / (t["id"] + ".takx"); subprocess.run([takc, "-e", "-x", "-p4m", "-tn1", "-overwrite", "-q", str(t["wav_path"]), str(f)], check=True); return f.stat().st_size
def go(a):
    n, env, t = a; o = work / f"{n}_{t['id']}.sac"; d = work / f"{n}_{t['id']}.dump"; d.unlink(missing_ok=True)
    e = {**os.environ, **dict(x.split("=", 1) for x in env.split()), "SAC_DUMP": str(d)}
    t0 = time.time(); subprocess.run([sac, "--encode", "--normal", str(t["wav_path"]), str(o)], env=e, check=True, stdout=subprocess.DEVNULL); s = time.time() - t0
    r = subprocess.run([oracle, str(t["wav_path"]), str(d)], stdout=subprocess.PIPE, text=True, check=True).stdout
    m = re.search(r"rans (\d+) adaptive (\d+)", r); z = o.stat().st_size; o.unlink(); d.unlink()
    return z, int(m[1]), int(m[2]), s
rows = [[x.strip() for x in l.split("|")] for l in Path(spec).read_text().splitlines() if l.strip() and not l.startswith("#")]
with ThreadPoolExecutor(4) as ex:
    B = dict(zip([t["id"] for t in T], ex.map(base, T))); tot = sum(B.values()); print(f"-p4m {tot} on {len(T)} tracks", flush=True)
    for n, env in rows:
        R = dict(zip([t["id"] for t in T], ex.map(go, [(n, env, t) for t in T])))
        p = lambda k: 100 * (sum(r[k] for r in R.values()) / tot - 1)
        print(f"{n:22s} Sac's coder {p(0):+.3f}%  its residual in TAKX's coder {p(1):+.3f}%  ideal adaptive coder {p(2):+.3f}%  {sum(r[3] for r in R.values()):5.0f} s | "
              + " ".join(f"{i[:2]}:{100*(r[0]/B[i]-1):+.2f}/{100*(r[1]/B[i]-1):+.2f}" for i, r in R.items()), flush=True)
