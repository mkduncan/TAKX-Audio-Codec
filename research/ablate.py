"""Encoder settings against the released encoder: bytes and CPU time, every stream decoded by the RELEASED program and compared.
Usage: ablate.py <new takc> <released takc> <file with lines 'name | preset | RX_A=1 RX_B=2 | extra options'>"""
import os, sys, time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
sys.path.insert(0, "tools")
from bench_public import load_manifest, prepare_excerpts, extract_wav_pcm
new, old, spec = sys.argv[1:4]
only = sys.argv[4].split(",") if len(sys.argv) > 4 else None
work = Path("work").resolve(); work.mkdir(exist_ok=True)
man, _ = load_manifest(Path("tools/public_corpus_v2.json"))
T = prepare_excerpts(man, Path("bench_corpus_cache"), work, None)
if only: T = [t for t in T if t["id"][:2] in only]
rep = {"p0": 6, "p1": 2}
def cpu(cmd, env):
    import subprocess
    p = subprocess.Popen(cmd, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    _, st, ru = os.wait4(p.pid, 0)
    assert st == 0, cmd
    return ru.ru_utime + ru.ru_stime
def job(name, exe, preset, env, extra, t):
    o = work / f"{name}_{t['id']}.takx"; d = work / f"{name}_{t['id']}.wav"
    c = min(cpu([exe, "-e", "-x", "-" + preset, "-tn1", "-overwrite", "-q", *extra, str(t["wav_path"]), str(o)], env) for _ in range(rep.get(preset, 1)))
    dc = cpu([old, "-d", "-tn1", "-overwrite", "-q", str(o), str(d)], env)
    assert extract_wav_pcm(d)[4] == t["pcm"], (name, t["id"])
    n = o.stat().st_size; o.unlink(); d.unlink()
    return n, c, dc
base = {}
pcm = sum(len(t["pcm"]) for t in T); v1 = {t["id"] for t in T if t["id"][:2] <= "06"}
print(f"{'setting':34s} {'bytes':>10s} {'%PCM':>7s} {'size':>8s} {'corpus1':>8s} {'enc CPU':>8s} {'x base':>7s} {'dec CPU':>8s}  largest changes per track", flush=True)
for line in Path(spec).read_text().splitlines():
    if not line.strip() or line.startswith("#"): continue
    name, preset, env, extra = ([x.strip() for x in line.split("|")] + ["", "", ""])[:4]
    e = {**os.environ, **dict(x.split("=") for x in env.split())}
    exe = old if name.startswith("rel_") else new
    with ThreadPoolExecutor(4) as ex:
        R = dict(zip([t["id"] for t in T], ex.map(lambda t: job(name, exe, preset, e, extra.split(), t), T)))
    b = sum(r[0] for r in R.values()); c = sum(r[1] for r in R.values()); dc = sum(r[2] for r in R.values()); b1 = sum(R[i][0] for i in v1)
    if name.startswith("base_"): base[preset] = (b, c, b1, R)
    B = base.get(preset, (b, c, b1, R))
    ch = sorted(((R[i][0] / B[3][i][0] - 1) * 100, i[:2]) for i in R)
    print(f"{name:34s} {b:10d} {100*b/pcm:7.3f} {(b/B[0]-1)*100:+7.3f}% {(b1/B[2]-1)*100:+7.3f}% {c:8.2f} {c/B[1]:7.3f} {dc:8.2f}  "
          + " ".join(f"{i}:{x:+.2f}" for x, i in ch[:3] + ch[-3:]), flush=True)
