"""Sizes of every codec on corpus 2 (its first six tracks are corpus 1), each decoded and compared, and a one-thread time pass."""
import argparse, json, statistics, sys, time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
from codecs_list import build, one, run  # noqa: E402
from bench_public import load_manifest, prepare_excerpts  # noqa: E402

ap = argparse.ArgumentParser()
ap.add_argument("--tool", action="append", default=[])
ap.add_argument("--keys", default="")
ap.add_argument("--manifest", default="tools/public_corpus_v2.json")
ap.add_argument("--cache", default="bench_corpus_cache")
ap.add_argument("--jobs", type=int, default=4)
ap.add_argument("--time-keys", default="")
ap.add_argument("--time-tracks", default="03,07,09,12")
ap.add_argument("--rounds", type=int, default=3)
ap.add_argument("--out", required=True)
a = ap.parse_args()
work = Path("work").resolve(); work.mkdir(exist_ok=True)
tools = dict(x.split("=", 1) for x in a.tool)
S = build(tools)
man, _ = load_manifest(Path(a.manifest))
T = prepare_excerpts(man, Path(a.cache), work, tools.get("flac"))
keys = [k for k in (a.keys.split(",") if a.keys else S) if k in S]
total = sum(len(t["pcm"]) for t in T)
print(f"{len(T)} tracks, {total} PCM bytes; {len(keys)} codecs", flush=True)
res = {}
t0 = time.time()
if a.keys != "none":
    with ThreadPoolExecutor(a.jobs) as ex:
        fut = {(k, t["id"]): ex.submit(one, S[k], t, work, k) for k in keys for t in T}
        for k in keys:
            res[k] = {t["id"]: fut[k, t["id"]].result() for t in T}
            r = res[k]
            good = {i: v for i, v in r.items() if isinstance(v, list)}
            bad = {i: v for i, v in r.items() if isinstance(v, str)}
            pcm = sum(len(t["pcm"]) for t in T if t["id"] in good)
            v1 = [t for t in T if t["id"][:2] <= "06"]
            f1 = [t for t in v1 if t["id"] in good]
            print(f"SIZE {k:14s} tracks {len(good):2d} bytes {sum(v[0] for v in good.values()):10d} of {pcm:10d} = {100*sum(v[0] for v in good.values())/max(pcm,1):7.3f}%"
                  f"  v1 {sum(good[t['id']][0] for t in f1):10d} ({len(f1)})  CPU enc {sum(v[1] for v in good.values()):8.1f}s dec {sum(v[2] for v in good.values()):7.1f}s  [{time.time()-t0:.0f}s]", flush=True)
            for i, v in bad.items():
                print(f"  BAD {k} {i}: {v}", flush=True)
    print("\nPER TRACK, % of PCM")
    for t in T:
        print(t["id"], " ".join(f"{k}={100*res[k][t['id']][0]/len(t['pcm']):.2f}" for k in keys if isinstance(res[k][t["id"]], list)), flush=True)
tk = [k for k in a.time_keys.split(",") if k in S]
if tk:
    print("\nTIMES, one thread, process start included, median of rounds (range)")
    sel = [t for t in T if t["id"][:2] in a.time_tracks.split(",")]
    enc = {k: [[] for _ in sel] for k in tk}; dec = {k: [[] for _ in sel] for k in tk}; sz = dict.fromkeys(tk, 0)
    for r in range(a.rounds):
        for n, t in enumerate(sel):
            for k in tk:
                e, d, ext, env, ok = S[k]
                if not ok(t): continue
                fe, fd = work / f"t{ext}", work / "t.wav"
                fe.unlink(missing_ok=True); fd.unlink(missing_ok=True)
                rc, w, c, o = run(e(t["wav_path"], fe), env); assert rc == 0, (k, o)
                enc[k][n].append(w)
                if r == 0: sz[k] += fe.stat().st_size
                rc, w, c, o = run(d(fe, fd), env); assert rc == 0, (k, o)
                dec[k][n].append(w)
    mb = sum(len(t["pcm"]) for t in sel) / 1e6
    for k in tk:
        E = [sum(x[r] for x in enc[k]) for r in range(a.rounds)]; D = [sum(x[r] for x in dec[k]) for r in range(a.rounds)]
        print(f"TIME {k:14s} size {100*sz[k]/mb/1e6:6.2f}%  enc {mb/statistics.median(E):8.2f} MB/s ({mb/max(E):.2f}-{mb/min(E):.2f})  dec {mb/statistics.median(D):8.2f} MB/s ({mb/max(D):.2f}-{mb/min(D):.2f})", flush=True)
        res.setdefault("time", {})[k] = {"enc": E, "dec": D, "mb": mb}
json.dump(res, open(a.out, "w"))
