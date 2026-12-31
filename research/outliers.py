"""Which left-out search step costs the files that lose most? One step is put back at a time.
outliers.py <released takc> <fast takc>"""
import json, os, random, subprocess, sys, time, urllib.parse, urllib.request
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
sys.path.insert(0, "tools")
from bench_public import extract_wav_pcm
rel, fast = sys.argv[1:3]
work = Path("work2").resolve(); work.mkdir(exist_ok=True)
H = {"User-Agent": "lossless-audio-statistics/1.0"}
P0 = "RX_WIN0=1 RX_SCHUR=1 RX_WNC=12 RX_QCC=4 RX_PICK0=1"; P1 = "RX_KEEP=1 RX_NOFD=2 RX_NOYW=1 RX_NODIFF=1 RX_TAPS=1 RX_PICK1=2"
P2 = "RX_NOFD=2 RX_NODIFF=1 RX_NOFINE=1 RX_NODSH=1 RX_NOPOL=1 RX_NOCOV=1 RX_NOIRLS=1 RX_TAPS=4 RX_KEEP=2 RX_WIN2=1"
P4 = "RX_NOFD=2 RX_NODIFF=1 RX_NOFINE=1 RX_NODSH=1 RX_NOPOL=1 RX_NOIRLS=1 RX_NOCOV=1 RX_KEEP=2 RX_TAPS=4"
FILES = ["ys-652", "ssr071gMadAndGagua", "ys-668", "TPZ24", "UN0247", "zerocolzerozero", "wynonna-wynonna", "ShowYourTeethLp", "ys-376"]
def get(u, t=60):
    for k in range(3):
        try: return json.load(urllib.request.urlopen(urllib.request.Request(u, headers=H), timeout=t))
        except Exception as e: err = e; time.sleep(3)
    raise err
def wav(p):
    u = "https://archive.org/advancedsearch.php?" + urllib.parse.urlencode({"q": f"identifier:{p}*", "fl[]": "identifier", "rows": 5, "page": 1, "output": "json"})
    i = get(u)["response"]["docs"][0]["identifier"]
    f = [x for x in get(f"https://archive.org/metadata/{i}").get("files", []) if x.get("format") in ("Flac", "24bit Flac", "WAVE", "AIFF") and x.get("source") == "original"]
    f = random.Random(i).choice(f); u = f"https://archive.org/download/{i}/" + urllib.parse.quote(f["name"])
    s = next(x for x in json.loads(subprocess.run(["ffprobe", "-v", "error", "-show_streams", "-of", "json", u], capture_output=True, timeout=90).stdout)["streams"] if x["codec_type"] == "audio")
    dur = float(s.get("duration", 60)); b = int(s.get("bits_per_raw_sample") or s.get("bits_per_sample") or 16); w = work / (p + ".wav")
    subprocess.run(["ffmpeg", "-nostdin", "-y", "-v", "error", "-ss", str(max(0, dur / 2 - 7)), "-t", "15", "-i", u, "-map_metadata", "-1", "-fflags", "+bitexact", "-c:a", f"pcm_s{b}le", str(w)], check=True, timeout=180)
    return w
def size(a):
    w, exe, env, arg = a; k = f"{abs(hash((str(w), env, arg, exe)))}"; o = work / (k + ".takx"); d = work / (k + ".wav")
    subprocess.run([exe, "-e", "-x", arg, "-tn1", "-overwrite", "-q", str(w), str(o)], check=True, env={**os.environ, **dict(x.split("=") for x in env.split())})
    subprocess.run([rel, "-d", "-tn1", "-overwrite", "-q", str(o), str(d)], check=True)
    assert extract_wav_pcm(d)[4] == extract_wav_pcm(w)[4]
    n = o.stat().st_size; o.unlink(); d.unlink(); return n
W = {}
for p in FILES:
    try: W[p] = wav(p)
    except Exception as e: print(p, "not read", type(e).__name__, str(e)[:100])
print(f"{'setting':34s}" + "".join(f"{p[:11]:>12s}" for p in W), flush=True)
for pre, full, minus in (("p2", P2, P2.split() + ["RX_NC1"]), ("p1", P1, P1.split()), ("p0", P0, P0.split()), ("p4m", P4, P4.split())):
    base = None
    S = [("release", rel, ""), ("all left out", fast, full)] + [("with " + m.split("=")[0][3:], fast, " ".join(x for x in full.split() if x != m)) for m in minus if m in full]
    if pre == "p2": S += [("with FD=1 only", fast, full.replace("RX_NOFD=2", "RX_NOFD=1")), ("with FD, COV, TAPS", fast, " ".join(x for x in full.split() if not x.startswith(("RX_NOFD", "RX_NOCOV", "RX_TAPS"))))]
    if pre == "p0": S += [("frame 4096", fast, full + " RX_FRAME=4096"), ("order 32", fast, full + " RX_ORD0=32"), ("nlms", fast, full + " RX_NLMS0=1 RX_NL1=1"), ("wnc 9", fast, full.replace("WNC=12", "WNC=9")), ("grid 1", fast, full + " RX_GRID0=1"), ("Burg", fast, full + " RX_BURG0=1")]
    for name, exe, env in S:
        with ThreadPoolExecutor(4) as ex: R = list(ex.map(size, [(w, exe, env, "-" + pre) for w in W.values()]))
        if base is None: base = R; print(f"{pre + ' release, bytes':34s}" + "".join(f"{x:12d}" for x in R), flush=True)
        else: print(f"{pre + ' ' + name:34s}" + "".join(f"{100*(x/y-1):+11.2f}%" for x, y in zip(R, base)), flush=True)
