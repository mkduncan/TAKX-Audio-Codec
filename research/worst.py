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
FILES = ["ShadowsDoNotDwell", "ys-376", "ys-379", "ys-652", "unfound17", "VB01_Vate", "va-a-tribute-to-the-exorcist", "TPZ24", "UN0247", "wendale-abbey", "UN0292", "Utopia_989"]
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
F = "RX_WIN0=1 RX_SCHUR=1 RX_WNC=12 RX_PICK0=1"; N = F + " RX_QCC=4"; L = N + " RX_LEAN=1"; Q = L + " RX_LEANQ=1"; C = Q + " RX_NLMS0=1 RX_FRAME=16384 RX_LEANP=32 RX_LEANC=1:3:1:3"
S = [("release", rel, ""), ("fit, released stereo", fast, F), ("fit, cheap stereo", fast, N), ("short", fast, L), ("short, residual stereo", fast, Q), ("  frame difference", fast, Q + " RX_LEANFD=1"), ("  frame difference, grid 1", fast, Q + " RX_LEANFD=1 RX_LEANG=1"), ("  frame difference, order 32", fast, Q + " RX_LEANFD=1 RX_LEANP=32")]
S += [(f"  grid {g}", fast, Q + f" RX_LEANG={g}") for g in (1, 2, 3)] + [(f"  window edge n/{w}", fast, Q + f" RX_LEANW={w}") for w in (2, 4, 32)] + [(f"  noise 1e-{w}", fast, Q.replace("WNC=12", f"WNC={w}")) for w in (6, 9, 15)]
S += [(f"  frame {f}", fast, Q + f" RX_FRAME={f}") for f in (2048, 4096, 8192, 16384)] + [("  order 32", fast, Q + " RX_LEANP=32"), ("  entropy hysteresis 0", fast, Q + " RX_LEANH=0"), ("stage 32", fast, C), ("stage 32, frame 4096", fast, C.replace("16384", "4096")), ("stage 32, frame difference", fast, C + " RX_LEANFD=1"), ("256+32+16, frame difference", fast, C.replace("1:3:1:3", "4:3,1:3,0:3:0") + " RX_LEANFD=1")]
base = None
for name, exe, env in S:
    with ThreadPoolExecutor(4) as ex: R = list(ex.map(size, [(w, exe, env, "-p0") for w in W.values()]))
    if base is None: base = R; print(f"{'release, bytes':34s}" + "".join(f"{x:12d}" for x in R), flush=True)
    else: print(f"{name:34s}" + "".join(f"{100*(x/y-1):+11.2f}%" for x, y in zip(R, base)), flush=True)
import hashlib
def h(env, simd):
    s = hashlib.sha256()
    for w in W.values():
        o = work / "h.takx"; subprocess.run([fast, "-e", "-x", "-p0", "-tn1", "-overwrite", "-q", str(w), str(o)], check=True, env={**os.environ, **dict(x.split("=") for x in env.split()), **({} if simd else {"TAKX_DISABLE_SIMD": "1"})}); s.update(o.read_bytes())
    return s.hexdigest()[:16]
for n, e in (("short + fd", Q + " RX_LEANFD=1"), ("stage 32 + fd", C + " RX_LEANFD=1")): print("same bytes with and without SIMD:", n, h(e, 1), h(e, 0), flush=True)
