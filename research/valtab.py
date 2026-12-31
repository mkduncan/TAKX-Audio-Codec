"""A table of the used sample values in the stream: sizes, times, what stays the same, what a released decoder says.
valtab.py <experimental takc> <released takc>"""
import os, statistics as st, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import numpy as np
sys.path.insert(0, "tools")
from bench_public import load_manifest, prepare_excerpts, extract_wav_pcm, canonical_wav_bytes
new, rel = sys.argv[1:3]
work = Path("work").resolve(); work.mkdir(exist_ok=True)
man, _ = load_manifest(Path("tools/public_corpus_v2.json"))
T = prepare_excerpts(man, Path("bench_corpus_cache"), work, None); SRC = {t["id"][:2]: t for t in T}
LEAN = "RX_WIN0=1 RX_SCHUR=1 RX_WNC=12 RX_QCC=4 RX_PICK0=1 RX_LEAN=1 RX_LEANQ=1 RX_LEANFD=1 RX_LEANSH=1 RX_LEANFB=2"
def cpu(cmd, env=None):
    p = subprocess.Popen([str(c) for c in cmd], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE); err = p.stderr.read(); _, s, ru = os.wait4(p.pid, 0)
    return s, ru.ru_utime + ru.ru_stime, err.decode(errors="replace").strip()
def job(a):
    t, pre, env, tag = a; w = t["wav_path"]; r = []
    for v in ("", " RX_VTAB=1"):
        o = work / f"{t['id']}{tag}{len(v)}.takx"; d = work / f"{t['id']}{tag}{len(v)}.wav"; e = {**os.environ, **dict(x.split("=") for x in (env + v).split())}
        s, _, err = cpu([new, "-e", "-x", "-" + pre, "-tn1", "-overwrite", "-q", w, o], e); assert s == 0, (t["id"], err)
        s, _, err = cpu([new, "-d", "-tn2", "-overwrite", "-q", o, d]); assert s == 0, (t["id"], err)
        assert extract_wav_pcm(d)[4] == t["pcm"], ("NOT EQUAL", t["id"], pre); d.unlink(); b = o.read_bytes()
        if v and b != r[0]: s, _, err = cpu([rel, "-d", "-overwrite", "-q", o, d]); r.append((s != 0, d.exists(), err))
        else: r.append(b)
        if v: r.append(b)
        o.unlink()
    return t["id"], len(r[0]), len(r[2]), None if r[1] == r[0] else r[1]
def table(name, L, sets):
    for tag, pre, env in sets:
        with ThreadPoolExecutor(4) as ex: R = list(ex.map(job, [(t, pre, env, tag) for t in L]))
        a, b = sum(r[1] for r in R), sum(r[2] for r in R); use = [r for r in R if r[3] is not None]
        print(f"{name} {tag:8s} {a} -> {b} {100*(b/a-1):+.3f}% | table used in {len(use)} of {len(R)}, the others byte for byte as before | " + " ".join(f"{r[0][:24]}:{100*(r[2]/r[1]-1):+.2f}" for r in use), flush=True)
        if use: print(f"      released decoder: refused {sum(r[3][0] for r in use)} of {len(use)}, output left {sum(r[3][1] for r in use)}, says {sorted({r[3][2] for r in use})}", flush=True)
table("corpus 2", T, [("p0", "p0", ""), ("p0 new", "p0", LEAN), ("p2", "p2", ""), ("p4m", "p4m", "")])
def ints(i, secs=15):
    t = SRC[i]; b = t["bits_per_sample"]; raw = np.frombuffer(t["pcm"], np.uint8).reshape(-1, b // 8)
    x = np.frombuffer(t["pcm"], "<i2").astype(np.int64) if b == 16 else raw[:, 0].astype(np.int64) | raw[:, 1].astype(np.int64) << 8 | raw[:, 2].astype(np.int8).astype(np.int64) << 16
    return x.reshape(-1, t["channels"])[: secs * t["sample_rate"]], t["sample_rate"]
K = []
def add(name, x, sr, bits):
    m = 1 << (bits - 1); x = np.clip(np.rint(x), -m, m - 1).astype(np.int64)
    pcm = x.astype("<i2").tobytes() if bits == 16 else x.astype("<i4").view(np.uint8).reshape(-1, 4)[:, :3].tobytes()
    p = work / f"k_{name}.wav"; p.write_bytes(canonical_wav_bytes(pcm, sr, x.shape[1], bits, sample_format="pcm")); K.append({"id": name, "wav_path": p, "pcm": pcm})
rng = np.random.default_rng(1)
for n, i in (("rock", "07"), ("piano", "03")):
    x, sr = ints(i); r = np.rint
    add(f"{n}_unchanged", x, sr, 16); add(f"{n}_+1.5dB", x * 10 ** .075, sr, 16); add(f"{n}_-3dB_then_+3dB", r(x * 10 ** -.15) * 10 ** .15, sr, 16); add(f"{n}_x1.3", r(x * .7) * 1.3, sr, 16)
    add(f"{n}_-6dB_16bit", x * .5, sr, 16); add(f"{n}_24bit_-1.6dB", x * 256 * .83, sr, 24); add(f"{n}_24bit_-1.6dB_dither16", r(x * .83 + rng.random(x.shape) - rng.random(x.shape)) * 256, sr, 24)
    add(f"{n}_pad24", x * 256, sr, 24); add(f"{n}_+1.5dB_noise1", r(x * 10 ** .075 * 2) + rng.integers(-1, 2, x.shape), sr, 16)
    y = x.astype(float).copy(); y[len(y) // 2:] = y[len(y) // 2:] * 1.4; add(f"{n}_half_x1.4", y, sr, 16); add(f"{n}_fade24", x * 256 * np.linspace(1, 0, len(x))[:, None], sr, 24)
    add(f"{n}_ch_gains", x * np.array([[1.41, 1.19]]), sr, 16)
    mu = lambda v: np.sign(v) * (np.floor(np.log1p(255 * np.abs(v) / 32768) / np.log(256) * 127 + .5)); un = lambda c: np.sign(c) * 32768 / 255 * (256 ** (np.abs(c) / 127) - 1); add(f"{n}_ulaw", un(mu(x)), sr, 16)
print()
for t in K:
    i, a, b, u = job((t, "p2", "", "k")); print(f"kind {i:28s} p2 {100*a/len(t['pcm']):6.2f}% -> {100*b/len(t['pcm']):6.2f}% {100*(b/a-1):+7.2f}% {'table' if u else 'as before'}", flush=True)
print("\nCPU seconds, one thread, all tracks, median of 5 [range]")
E = {}
for r in range(5):
    for tag, pre, env in (("p0 new", "p0", LEAN), ("p0 new + table", "p0", LEAN + " RX_VTAB=1"), ("p2", "p2", ""), ("p2 + table", "p2", "RX_VTAB=1")):
        if pre == "p2" and r > 2: continue
        e = {**os.environ, **dict(x.split("=") for x in env.split())}; o = work / "t.takx"; ea = da = 0
        for t in T:
            ea += cpu([new, "-e", "-x", "-" + pre, "-tn1", "-overwrite", "-q", t["wav_path"], o], e)[1]; da += cpu([new, "-d", "-tn1", "-overwrite", "-q", o, work / "t.wav"])[1]
        E.setdefault(tag, []).append((ea, da))
for tag, v in E.items(): print(f"{tag:16s} encode {st.median(x[0] for x in v):7.2f} [{min(x[0] for x in v):.2f}-{max(x[0] for x in v):.2f}] decode {st.median(x[1] for x in v):6.2f} [{min(x[1] for x in v):.2f}-{max(x[1] for x in v):.2f}]")
