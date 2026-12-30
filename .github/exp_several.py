import glob, os, random, statistics, struct, subprocess, sys, time, wave, math
from pathlib import Path

def exe(root):
    found = [p for p in glob.glob(root + "/b/**/takc*", recursive=True) if os.path.basename(p) in ("takc", "takc.exe") and os.path.isfile(p)]
    return found[0]

takc = {"old": exe("../old"), "new": exe(".")}
rate, seconds, files = 44100, 30, 400
random.seed(1)
one = bytearray()
for i in range(rate * seconds):
    v = int(9000 * math.sin(i * 0.05) + 5000 * math.sin(i * 0.0131) + random.randrange(-300, 300))
    one += struct.pack("<hh", v, v // 2)
src, lib = Path("src_music"), Path("lib_music")
for n in range(files):
    p = src / f"album {n // 20:02d}" / f"{n:03d}.wav"
    p.parent.mkdir(parents=True, exist_ok=True)
    shift = n * 4 * 97
    with wave.open(str(p), "wb") as w:
        w.setnchannels(2); w.setsampwidth(2); w.setframerate(rate)
        w.writeframes(bytes(one[shift:] + one[:shift]))
subprocess.run([takc["new"], "-e", "-x", "-p0", "-q", str(src), str(lib)], check=True, stdout=subprocess.DEVNULL)
print("cores", os.cpu_count(), flush=True)

def check(which, threads):
    began = time.perf_counter()
    r = subprocess.run([takc[which], "--verify", f"-tn{threads}", "--source", str(src), str(lib)], capture_output=True)
    return time.perf_counter() - began, (r.returncode, r.stdout, r.stderr)

def cold():
    if sys.platform == "linux":
        subprocess.run("sync; echo 3 | sudo tee /proc/sys/vm/drop_caches >/dev/null", shell=True, check=True)
    elif sys.platform == "darwin":
        subprocess.run(["sudo", "purge"], check=True)

for name, prepare in (("in memory", None), ("from disk", cold)):
    if prepare and sys.platform == "win32":
        continue
    for threads in (4, 1):
        times = {"old": [], "new": []}
        said = set()
        for turn in range(7 if threads == 4 else 3):
            for which in (("old", "new"), ("new", "old"))[turn % 2]:
                if prepare:
                    prepare()
                t, result = check(which, threads)
                times[which].append(t)
                said.add(result)
        old, new = (statistics.median(times[w]) for w in ("old", "new"))
        print(f"{sys.platform} {name}, -tn{threads}: old {old:.3f} s, new {new:.3f} s, {old / new:.2f}x, results {len(said)}", {w: [round(t, 2) for t in v] for w, v in times.items()}, flush=True)
        print(sorted(said)[0][0], sorted(said)[0][1][-200:], flush=True)
