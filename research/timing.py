"""One thread, one program at a time, in turns: median of the rounds and range of user+system CPU seconds and bytes.
Usage: timing.py <spec> <rounds> name=path...   spec lines: 'name | tool | environment | arguments (encode)'
Every stream is decoded: takc streams by the released program (tool 'rel'), FLAC by flac, and compared once."""
import os, sys, statistics as st, subprocess
from pathlib import Path
sys.path.insert(0, "tools")
from bench_public import load_manifest, prepare_excerpts, extract_wav_pcm
spec, rounds = sys.argv[1], int(sys.argv[2])
tool = dict(x.split("=", 1) for x in sys.argv[3:])
work = Path("work").resolve(); work.mkdir(exist_ok=True)
man, _ = load_manifest(Path("tools/public_corpus_v2.json"))
T = [t for t in prepare_excerpts(man, Path("bench_corpus_cache"), work, None) if t["id"][:2] in os.environ.get("TR", t["id"][:2]).split(",")]
cov = [t["id"] for t in T if t["channels"] == 2 and t["bits_per_sample"] in (16, 24) and "float" not in t["id"]]
groups = {"all": [t["id"] for t in T], "stereo of 16 and 24 bit (the short path)": cov, "16-bit stereo": [i for i in cov if "16b" in i], "24-bit stereo": [i for i in cov if "24b" in i], "all others": [t["id"] for t in T if t["id"] not in cov]}
def cpu(cmd, env):
    p = subprocess.Popen([str(c) for c in cmd], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    _, s, ru = os.wait4(p.pid, 0)
    return (ru.ru_utime + ru.ru_stime, ru.ru_maxrss) if s == 0 else None
rows = [[x.strip() for x in l.split("|")] for l in Path(spec).read_text().splitlines() if l.strip() and not l.startswith("#")]
E, D, B, M = {}, {}, {}, {}
for r in range(rounds):
    for name, tl, envs, args in rows:
        env = {**os.environ, **dict(x.split("=") for x in envs.split())}
        for t in T:
            k = (name, t["id"]); w = t["wav_path"]; d = work / "d.wav"; o = work / ("o.flac" if tl == "flac" else "o.takx")
            if tl == "flac":
                a = cpu([tool["flac"], *args.split(), "-s", "-f", "-o", o, w], env); 
                b = cpu([tool["flac"], "-d", "-s", "-f", "-o", d, o], env) if a else None
            else:
                a = cpu([tool[tl], "-e", "-x", "-tn1", "-overwrite", "-q", *args.split(), w, o], env)
                b = cpu([tool["rel"], "-d", "-tn1", "-overwrite", "-q", o, d], env) if a else None
            if not a or not b:
                continue
            if r == 0:
                assert extract_wav_pcm(d)[4] == t["pcm"], k
                B[k] = o.stat().st_size
            E.setdefault(k, []).append(a[0]); D.setdefault(k, []).append(b[0]); M[name] = max(M.get(name, 0), a[1])
pcm = {t["id"]: len(t["pcm"]) for t in T}
for g, ids in groups.items():
    if not ids: continue
    print(f"\n== {g}: {len(ids)} tracks, CPU seconds, median of {rounds} [range]")
    print(f"{'setting':26s} {'%PCM':>7s} {'encode':>22s} {'x release':>9s} {'MB/s':>7s} {'decode':>22s} {'x release':>9s} {'MB/s':>7s} {'peak MiB':>8s}")
    first = {}
    for name, tl, envs, args in rows:
        I = [i for i in ids if (name, i) in B]
        n = sum(pcm[i] for i in I)
        e = [sum(E[name, i][r] for i in I) for r in range(rounds)]; d = [sum(D[name, i][r] for i in I) for r in range(rounds)]
        first.setdefault(name.split("_")[0], (st.median(e), st.median(d)))
        fe, fd = first[name.split("_")[0]]
        note = "" if len(I) == len(ids) else f"  ({len(I)} tracks)"
        print(f"{name:26s} {100*sum(B[name, i] for i in I)/n:7.3f} {st.median(e):8.2f} [{min(e):.2f}-{max(e):.2f}] {st.median(e)/fe:9.3f} {n/1e6/st.median(e):7.1f} "
              f"{st.median(d):8.2f} [{min(d):.2f}-{max(d):.2f}] {st.median(d)/fd:9.3f} {n/1e6/st.median(d):7.1f} {M[name]/1024:8.1f}{note}", flush=True)

print(chr(10) + "PER TRACK, % against p1_release (p1), p2_release (p2)")
names = [r[0] for r in rows]
for t in T:
    i = t["id"]
    print(i[:26].ljust(27) + " ".join(f"{n}:{100*(B[n, i]/B['p1_release', i]-1):+.2f}/{100*(B[n, i]/B['p2_release', i]-1):+.2f}" for n in names if (n, i) in B and n not in ("p1_release", "p2_release")))
