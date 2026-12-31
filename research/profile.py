"""Where 2.18.0's time goes: sampled CPU profile per preset (one thread), then memory, start-up, thread scaling and seek cost."""
import os, re, statistics, subprocess, sys, time, collections
from pathlib import Path
sys.path.insert(0, "tools")
from bench_public import load_manifest, prepare_excerpts
takc_prof, takc = sys.argv[1:3]
work = Path("work").resolve(); work.mkdir(exist_ok=True)
man, _ = load_manifest(Path("tools/public_corpus_v2.json"))
T = prepare_excerpts(man, Path("bench_corpus_cache"), work, None)
by = {t["id"][:2]: t for t in T}
sh = lambda c, **k: subprocess.run(c, stdout=subprocess.PIPE, stderr=subprocess.PIPE, **k)
perf = next(str(p) for p in sorted(Path("/usr/lib").glob("linux-tools*/perf")) + sorted(Path("/usr/lib/linux-tools").glob("*/perf")))

def prof(tag, cmds):
    data = work / "p.data"
    script = work / "p.sh"; script.write_text("\n".join(" ".join(c) for c in cmds) + "\n")
    r = sh(["sudo", perf, "record", "-q", "-e", "cpu-clock", "-F", "499", "-g", "-o", str(data), "bash", str(script)])
    if r.returncode: print(r.stderr.decode()[-500:]); return
    sh(["sudo", "chmod", "644", str(data)])
    for title, extra in (("self", ["--no-children", "--sort", "symbol"]), ("inclusive", ["--children", "--sort", "symbol"])):
        r = sh([perf, "report", "-i", str(data), "--stdio", "--no-inline", "-g", "none", "--percent-limit", "0.8", "--comm", Path(takc_prof).name] + extra)
        rows = [l for l in r.stdout.decode().splitlines() if l.strip() and not l.startswith("#")]
        print(f"\n== {tag}: {title}")
        for l in rows[:34 if title == "self" else 40]: print("   ", re.sub(r"\s+", " ", l)[:170])
    sys.stdout.flush()

sel = {"p0": by.keys(), "p1": ["01", "04", "06", "07", "08", "09", "12"], "p2": ["03", "07", "09", "12"], "p3": ["03", "07", "12"], "p4m": ["03", "07", "12"]}
rep = {"p0": 4, "p1": 1, "p2": 1, "p3": 1, "p4m": 1}
for p, ids in sel.items():
    enc = [[takc_prof, "-e", "-x", "-" + p, "-tn1", "-overwrite", "-q", str(by[i]["wav_path"]), str(work / f"{p}_{i}.takx")] for i in ids]
    prof(f"encode {p}", enc * rep[p])
    dec = [[takc_prof, "-d", "-tn1", "-overwrite", "-q", str(work / f"{p}_{i}.takx"), str(work / "d.wav")] for i in ids]
    prof(f"decode {p}", dec * (6 if p in ("p0", "p1", "p2") else 4))

def run(cmd):
    t0 = time.perf_counter(); p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL); _, st, ru = os.wait4(p.pid, 0)
    assert st == 0, cmd
    return time.perf_counter() - t0, ru.ru_utime + ru.ru_stime, ru.ru_maxrss / 1024
def med(cmd, n=5):
    r = [run(cmd) for _ in range(n)]
    return f"{statistics.median(x[0] for x in r)*1000:8.1f} ms ({min(x[0] for x in r)*1000:.1f}-{max(x[0] for x in r)*1000:.1f}), CPU {statistics.median(x[1] for x in r)*1000:8.1f} ms, {max(x[2] for x in r):6.1f} MiB"
print("\n== start-up: file of 1 frame"); tiny = work / "tiny.wav"
raw = by["03"]["wav_path"].read_bytes(); import struct
from bench_public import canonical_wav_bytes
tiny.write_bytes(canonical_wav_bytes(by["03"]["pcm"][:4], 44100, 2, 16))
print("takc -version      ", med([takc, "-version"], 15))
for p in ("p0", "p2", "p4m"): print(f"encode tiny {p:4s}   ", med([takc, "-e", "-x", "-" + p, "-overwrite", "-q", str(tiny), str(work / "tiny.takx")], 15))
print("decode tiny        ", med([takc, "-d", "-overwrite", "-q", str(work / "tiny.takx"), str(work / "d.wav")], 15))
print("\n== threads and memory: tracks 01+03+09 joined (75 s, 16 bit)")
long = work / "long.wav"; long.write_bytes(canonical_wav_bytes(by["01"]["pcm"] + by["03"]["pcm"] + by["09"]["pcm"], 44100, 2, 16))
for p in ("p0", "p1", "p2", "p4m"):
    for n in (1, 2, 4):
        print(f"encode {p:4s} -tn{n}", med([takc, "-e", "-x", "-" + p, f"-tn{n}", "-overwrite", "-q", str(long), str(work / f"l{p}.takx")], 3 if p in ("p0", "p1", "p2") else 1), flush=True)
    for n in (1, 2, 4):
        print(f"decode {p:4s} -tn{n}", med([takc, "-d", f"-tn{n}", "-overwrite", "-q", str(work / f"l{p}.takx"), str(work / "d.wav")]), flush=True)
    print(f"seek   {p:4s} 0.1 s at 60 s", med([takc, "-d", "--seek=60s:60.1s", "-overwrite", "-q", str(work / f"l{p}.takx"), str(work / "d.wav")]), flush=True)
