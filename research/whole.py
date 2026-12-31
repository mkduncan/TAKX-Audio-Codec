"""Does a table of the used sample values hold for complete files? whole.py <experimental takc> <minutes>. Only statistics are printed; nothing is kept."""
import hashlib, json, os, random, subprocess, sys, time, urllib.parse, urllib.request, wave
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
fast = sys.argv[1]; END = time.time() + 60 * float(sys.argv[2])
work = Path("work3").resolve(); work.mkdir(exist_ok=True); H = {"User-Agent": "lossless-audio-statistics/1.0"}
BASE = "RX_WIN0=1 RX_SCHUR=1 RX_WNC=12 RX_QCC=4 RX_PICK0=1 RX_LEAN=1 RX_LEANQ=1 RX_LEANFD=1 RX_LEANSH=1 RX_LEANFB=2 RX_NLMS0=1 RX_FRAME=16384 RX_LEANP=32 RX_LEANC=3:3"
def get(u, t=90):
    for k in range(3):
        try: return json.load(urllib.request.urlopen(urllib.request.Request(u, headers=H), timeout=t))
        except Exception as e: err = e; time.sleep(4)
    raise err
def md5(p):
    h = hashlib.md5()
    with open(p, "rb") as f:
        while b := f.read(1 << 22): h.update(b)
    return h.hexdigest()
def one(p):
    if time.time() > END: return f"{p}: no time"
    try:
        i = next(x["identifier"] for x in get("https://archive.org/advancedsearch.php?" + urllib.parse.urlencode({"q": f"identifier:{p}*", "fl[]": "identifier", "rows": 5, "page": 1, "output": "json"}))["response"]["docs"])
        f = [x for x in get(f"https://archive.org/metadata/{i}").get("files", []) if x.get("format") in ("Flac", "24bit Flac", "WAVE", "AIFF") and x.get("source") == "original"]
        f = random.Random(i).choice(f)
        if int(f.get("size", 0)) > 500_000_000: return f"{p}: too large"
        u = f"https://archive.org/download/{i}/" + urllib.parse.quote(f["name"]); w = work / (p + ".wav")
        s = next(x for x in json.loads(subprocess.run(["ffprobe", "-v", "error", "-show_streams", "-of", "json", u], capture_output=True, timeout=120).stdout)["streams"] if x["codec_type"] == "audio")
        b = int(s.get("bits_per_raw_sample") or s.get("bits_per_sample") or 16)
        subprocess.run(["ffmpeg", "-nostdin", "-y", "-v", "error", "-i", u, "-map", "0:a:0", "-map_metadata", "-1", "-fflags", "+bitexact", "-c:a", f"pcm_s{b}le", str(w)], check=True, timeout=600)
        n = w.stat().st_size; R = []; m = md5(w)
        for v in ("", " RX_VTAB=1"):
            o = w.with_suffix(".takx"); d = w.with_suffix(".d.wav")
            e = subprocess.run([fast, "-e", "-x", "-p0", "-tn1", "-overwrite", "-q", str(w), str(o)], check=True, capture_output=True, text=True, env={**os.environ, **dict(x.split("=") for x in (BASE + v + (" RX_VTABV=1" if v else "")).split())}).stderr.strip()
            subprocess.run([fast, "-d", "-tn1", "-overwrite", "-q", str(o), str(d)], check=True)
            assert md5(d) == m, "NOT EQUAL"; R.append(o.stat().st_size)
            flag = o.open("rb").read(6)[5] >> 6 & 1; o.unlink(); d.unlink()
        w.unlink(); secs = n / (int(s["sample_rate"]) * int(s["channels"]) * b / 8)
        return (p, b, int(s["sample_rate"]), secs, n, R[0], R[1], flag, e)
    except Exception as e:
        for q in work.glob(p + "*"): q.unlink()
        return f"{p}: {type(e).__name__} {str(e)[:100]}"
with ThreadPoolExecutor(3) as ex: G = list(ex.map(one, Path("research/ids.txt").read_text(encoding="utf-8").split()))
for g in G:
    if isinstance(g, str): print("  -", g)
    else: print(f"  {g[0]:37s} {g[1]}/{g[2]:6d} {g[3]:6.0f} s {100*g[5]/g[4]:6.2f}% -> {100*g[6]/g[4]:6.2f}% {100*(g[6]/g[5]-1):+7.2f}% {'table' if g[7] else 'no table'} | {g[8]}")
K = [g for g in G if not isinstance(g, str)]
print(f"{len(K)} complete files, {sum(g[4] for g in K)/1e6:.0f} MB, table in {sum(g[7] for g in K)}: {sum(g[5] for g in K)} -> {sum(g[6] for g in K)} bytes, {100*(sum(g[6] for g in K)/sum(g[5] for g in K)-1):+.2f}%, mean of files {sum(100*(g[6]/g[5]-1) for g in K)/len(K):+.2f}%")
